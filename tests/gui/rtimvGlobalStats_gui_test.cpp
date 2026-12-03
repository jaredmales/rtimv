/** \file rtimvGlobalStats_gui_test.cpp
 * \brief Check statistics controls, display scaling, masked-pixel rendering, and viewport behavior with FITS images.
 */

#include <QApplication>
#include <QCheckBox>
#include <QCursor>
#include <QEnterEvent>
#include <QEventLoop>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPalette>
#include <QProcess>
#include <QScrollBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTextBlock>
#include <QTextFragment>
#include <QTextLayout>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>

#include <mx/ioutils/fits/fitsFile.hpp>

#include "rtimvMainWindow.hpp"
#include "rtimvControlPanel.hpp"

namespace
{

/// Fail with a diagnostic independently of NDEBUG.
void require( bool condition /**< [in] required condition */, const char *message /**< [in] failure description */ )
{
    if( !condition )
    {
        throw std::runtime_error( message );
    }
}

/// Process ordinary UI events until a bounded condition is satisfied.
template <typename Predicate>
bool waitUntil( Predicate condition /**< [in] completion condition */ )
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 8 );
    while( !condition() && std::chrono::steady_clock::now() < deadline )
    {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
        std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
    }
    return condition();
}

/// Viewer exposing its foundation for pixel-value regression checks.
class TestWindow : public rtimvMainWindow
{
  public:
    /// Use normal viewer construction and configuration.
    using rtimvMainWindow::rtimvMainWindow;

    /// Expose the existing notification source for observing processed pixel values.
    using RTIMV_BASE::m_foundation;

    /// Expose the cached color mode to simulate an image received before a mode change.
    using RTIMV_BASE::m_colormode;

    /// Attach a test plugin through the same path as dynamically loaded plugins.
    using rtimvMainWindow::loadPlugin;

    /// Expose the statistics box for simulating scene selection notifications.
    using rtimvMainWindow::m_statsBox;

    /// Evaluate overlay opacity using a temporary image without running the image update pipeline.
    void sampleOverlay( QTextEdit *overlay, /**< [in,out] overlay whose background is updated */
                        QImage *image,      /**< [in] temporary displayed image, or null for unavailable image */
                        uint32_t width,     /**< [in] reported image width */
                        uint32_t height,    /**< [in] reported image height */
                        const std::function<void()> &refresh = {}
                        /**< [in] Optional plugin refresh using the temporary image. */
    );

    /// Return the visible warning border's outline in scene coordinates without refreshing its geometry.
    QRectF warningBorderSceneRect() const;
};

/// Dictionary plugin that reads viewer metadata during attachment and subsequent frames.
class ImageStatePlugin : public rtimvDictionaryInterface
{
    Q_OBJECT
    Q_INTERFACES( rtimvDictionaryInterface )

  public:
    /// Snapshot supplied before the first frame was processed.
    rtimv::imageState m_attachmentState;

    /// Capture the source metadata already available at attachment.
    int attachDictionary( dictionaryT *dictionary,         /**< [in] Shared dictionary. */
                          mx::app::appConfigurator &config /**< [in] Viewer configuration. */
                          ) override
    {
        static_cast<void>( dictionary );
        static_cast<void>( config );
        m_attachmentState = imageState();
        return 0;
    }

    /// Return this plugin's info overlay lines.
    std::vector<std::string> info() override
    {
        return {};
    }
};

QRectF TestWindow::warningBorderSceneRect() const
{
    require( m_borderBox && m_borderBox->isVisible(), "warning border is not visible" );
    return m_borderBox->mapRectToScene( m_borderBox->rect() );
}

void TestWindow::sampleOverlay(
    QTextEdit *overlay, QImage *image, uint32_t width, uint32_t height, const std::function<void()> &refresh )
{
    QImage *savedImage;
    uint32_t savedWidth;
    uint32_t savedHeight;
#ifndef RTIMV_GRPC
    std::vector<uint8_t> savedLightness;
#endif
    { // mutex scope
        uniqueLockT lock( m_calMutex );
        savedImage = m_qim;
        savedWidth = m_nx;
        savedHeight = m_ny;
        m_qim = image;
        m_nx = width;
        m_ny = height;
#ifndef RTIMV_GRPC
        savedLightness = m_lightness;
        m_lightness = { 0, 255 };
#endif
    }
    bool invoked = true;

    if( refresh )
    {
        refresh();
    }
    else
    {
        invoked = QMetaObject::invokeMethod(
            this, "mtxTry_fontLuminance", Qt::DirectConnection, Q_ARG( QTextEdit *, overlay ), Q_ARG( bool, false ) );
    }
    { // mutex scope
        uniqueLockT lock( m_calMutex );
        m_qim = savedImage;
        m_nx = savedWidth;
        m_ny = savedHeight;
#ifndef RTIMV_GRPC
        m_lightness = std::move( savedLightness );
#endif
    }

    require( invoked, "native overlay luminance method is not invokable" );
}

/// Position a viewport overlay over a chosen floating-point scene rectangle, including extreme coordinates.
void mapOverlayToScene( rtimvGraphicsView *view, /**< [in,out] view mapping the overlay into image coordinates */
                        QTextEdit *overlay,      /**< [in] viewport overlay to map */
                        const QRectF &region     /**< [in] desired scene footprint */
)
{
    const double sx = overlay->width() / region.width();
    const double sy = overlay->height() / region.height();
    view->setTransform( QTransform( sx, 0, 0, sy, overlay->x() - region.x() * sx, overlay->y() - region.y() * sy ) );
    view->horizontalScrollBar()->setValue( 0 );
    view->verticalScrollBar()->setValue( 0 );
    const QRectF mapped = view->mapToScene( overlay->geometry() ).boundingRect();
    if( std::abs( mapped.x() - region.x() ) >= 0.001 || std::abs( mapped.y() - region.y() ) >= 0.001 )
    {
        std::cerr << "requested scene origin " << region.x() << ',' << region.y() << "; mapped " << mapped.x() << ','
                  << mapped.y() << "; transform " << view->transform().m11() << ',' << view->transform().m22() << ','
                  << view->transform().dx() << ',' << view->transform().dy() << "; scroll "
                  << view->horizontalScrollBar()->value() << ',' << view->verticalScrollBar()->value() << "; overlay "
                  << overlay->x() << ',' << overlay->y() << ',' << overlay->width() << ',' << overlay->height() << '\n';
    }
    require( std::abs( mapped.x() - region.x() ) < 0.001 && std::abs( mapped.y() - region.y() ) < 0.001,
             "test could not position the overlay in scene coordinates" );
}

/// Check rendered character formatting rather than only the text cursor's insertion format.
void checkTextBackground( QTextEdit *text, /**< [in] Overlay whose existing characters are checked. */
                          int alpha        /**< [in] Expected background opacity of every text fragment. */
)
{
    bool found = false;

    for( auto block = text->document()->begin(); block.isValid(); block = block.next() )
    {
        for( auto entry = block.begin(); !entry.atEnd(); ++entry )
        {
            const auto fragment = entry.fragment();

            if( !fragment.isValid() || fragment.text().isEmpty() )
            {
                continue;
            }

            const auto background = fragment.charFormat().background();
            const int opacity = background.style() == Qt::NoBrush ? 0 : background.color().alpha();
            require( opacity == alpha, "rendered plugin characters retain an outdated background" );
            found = true;
        }
    }

    require( found, "plugin contains no rendered characters" );
}

/// Verify an optional external value-display plugin through the real native host and displayed-image sampler.
void checkValueDisplay( std::vector<std::string> args, /**< [in] Local or loopback viewer arguments. */
                        const QString &pluginPath      /**< [in] Shared plugin built against the matching Qt version. */
)
{
    std::vector<char *> pointers;

    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }

    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.resize( 640, 640 );
    window.show();
    require( waitUntil( [&]() { return window.connected() && window.nx() == 32 && window.ny() == 32; } ),
             "viewer did not receive the plugin-test image" );
    auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
    require( view, "graphics view missing" );
    window.setGlobalStats( true );
    require( waitUntil( [&]() { return window.globalStats().m_status == rtimv::globalStatsStatus::valid; } ),
             "native global statistics did not become available" );
    window.updateGlobalStatsOverlay();

    QTemporaryFile configuration;
    require( configuration.open(), "could not create plugin configuration" );
    const QByteArray settings = "[valueDisplay]\nkey1=offline.values.dx\nkey2=offline.values.dy\n";
    require( configuration.write( settings ) == settings.size() && configuration.flush(),
             "could not write plugin configuration" );
    mx::app::appConfigurator config;
    require( config.readConfig( configuration.fileName().toStdString() ) == 0, "could not read plugin configuration" );
    dictionaryT dictionary;
    dictionary["offline.values.dx"].setBlob( "-0.482", 7 );
    dictionary["offline.values.dy"].setBlob( "-1.898", 7 );
    QPluginLoader loader( pluginPath );
    auto *overlay = qobject_cast<rtimvOverlayInterface *>( loader.instance() );
    require( overlay, "could not load the value-display overlay interface" );
    rtimvOverlayAccess access;
    access.m_mainWindowObject = &window;
    access.m_graphicsView = view;
    access.m_dictionary = &dictionary;
    require( overlay->attachOverlay( access, config ) == 0, "value-display attachment failed" );
    auto *text = view->findChild<QTextEdit *>( "valueDisplayText" );
    require( text && text->isVisible(), "value-display text missing" );
    require( text->toPlainText() == "dx: -0.482\ndy: -1.898", "value-display content is incorrect" );
    require( text->currentFont() == view->globalStatsText()->currentFont(),
             "plugin font differs from native statistics" );
    require( text->textColor() == view->globalStatsText()->textColor(),
             "plugin text color differs from native statistics" );
    require( !text->geometry().intersects( view->globalStatsText()->geometry() ), "plugin overlaps native statistics" );

    const QString screenshot = qEnvironmentVariable( "RTIMV_TEST_SCREENSHOT" );

    if( !screenshot.isEmpty() )
    {
        require( window.grab().save( screenshot ), "could not save plugin appearance screenshot" );
    }

    view->setSceneRect( QRectF( -1e6, -1e6, 2e6, 2e6 ) );
    mapOverlayToScene( view, text, QRectF( 0, 16, 16, 8 ) );
    QImage image( 32, 32, QImage::Format_Indexed8 );
    image.setColorTable( { qRgb( 0, 0, 0 ), qRgb( 255, 255, 255 ) } );
    const auto refresh = [&]() { overlay->updateOverlay(); };

    for( int brightness : { 0, 1, 0 } )
    {
        image.fill( brightness );
        window.sampleOverlay( text, &image, 32, 32, refresh );
        checkTextBackground( text, brightness ? 150 : 0 );
        require( text->toPlainText() == "dx: -0.482\ndy: -1.898", "luminance refresh changed plugin values" );
    }

    // The stats widget lies above the values: only the values' image region is bright.
    for( int y = 16; y < image.height(); ++y )
    {
        for( int x = 0; x < image.width(); ++x )
        {
            image.setPixel( x, y, 1 );
        }
    }

    window.sampleOverlay( view->globalStatsText(), &image, 32, 32 );
    window.sampleOverlay( text, &image, 32, 32, refresh );
    require( view->globalStatsText()->textBackgroundColor().alpha() == 0,
             "mixed-image fixture did not leave native statistics over dark pixels" );
    checkTextBackground( text, 150 );

    image.fill( 0 );
    dictionary["offline.values.dx"].setBlob( "12.345", 7 );
    window.sampleOverlay( text, &image, 32, 32, refresh );
    require( text->toPlainText() == "dx: 12.345\ndy: -1.898",
             "changed values did not retain native adaptive formatting" );
    checkTextBackground( text, 0 );
    window.resize( 480, 480 );
    QCoreApplication::processEvents();
    window.updateGlobalStatsOverlay();
    overlay->updateOverlay();
    view->setSceneRect( QRectF( -1e6, -1e6, 2e6, 2e6 ) );
    mapOverlayToScene( view, text, QRectF( 0, 16, 16, 8 ) );
    image.fill( 1 );
    window.sampleOverlay( text, &image, 32, 32, refresh );
    checkTextBackground( text, 150 );
    require( !text->geometry().intersects( view->globalStatsText()->geometry() ),
             "plugin resize lost adaptive appearance or statistics separation" );
    require( loader.unload(), "value-display plugin did not unload" );
}

/// Verify clipped opacity sampling and center-entry behavior through the actual local or remote GUI.
void checkViewportBounds( std::vector<std::string> args /**< [in] viewer arguments */ )
{
    std::vector<char *> pointers;
    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }
    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.resize( 640, 640 );
    window.show();
    require( waitUntil( [&]() { return window.connected() && window.nx() == 32 && window.ny() == 32; } ),
             "viewer did not receive the viewport-test image" );
    auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
    require( view, "graphics view missing" );
    const QTransform savedTransform = view->transform();
    const QRectF savedSceneRect = view->sceneRect();
    view->setSceneRect( QRectF( -1e12, -1e12, 2e12, 2e12 ) );

    QTextEdit overlay( view );
    overlay.setGeometry( 0, 0, 20, 20 );
    overlay.setPlainText( "test" );
    overlay.show();
    QImage image( 4, 4, QImage::Format_Indexed8 );
    image.setColorTable( { qRgb( 0, 0, 0 ), qRgb( 255, 255, 255 ) } );
    image.fill( 1 );
    const QColor unchanged( 17, 34, 51, 77 );
    const QColor opaque( 0, 0, 0, 150 );
    const QColor transparent( 0, 0, 0, 0 );
    const auto checkBackground = [&]( const QRectF &region, const QColor &expected, uint32_t width, uint32_t height )
    {
        mapOverlayToScene( view, &overlay, region );
        overlay.setTextBackgroundColor( unchanged );
        window.sampleOverlay( &overlay, &image, width, height );
        require( overlay.textBackgroundColor() == expected, "overlay sampled the wrong image rectangle" );
    };

    // Entirely off-image overlays must not sample a fallback image rectangle or replace their existing background.
    for( const QRectF &region : { QRectF( -4, -4, 2, 2 ),
                                  QRectF( -3.58e9, -3.58e9, 2, 2 ),
                                  QRectF( 3.58e9, 3.58e9, 2, 2 ),
                                  QRectF( 6, 1, 2, 2 ),
                                  QRectF( 1, 6, 2, 2 ) } )
    {
        checkBackground( region, unchanged, 4, 4 );
    }

    checkBackground( QRectF( -1.5, -1.5, 2, 2 ), opaque, 4, 4 );
    checkBackground( QRectF( 3.5, 3.5, 2, 2 ), opaque, 4, 4 );
    checkBackground( QRectF( 0.1, 0.1, 0.5, 0.5 ), opaque, 1, 1 );
    checkBackground( QRectF( -1, -1, 8, 8 ), unchanged, 0, 4 );
    checkBackground( QRectF( -1, -1, 8, 8 ), unchanged, 4, 0 );
    checkBackground( QRectF( 6, 6, 2, 2 ), unchanged, 32, 32 );

    // Clipping a left-edge region must include only its dark edge pixel and exclude the bright rest of the image.
    image.fill( 1 );
    image.setPixel( 0, 0, 0 );
    checkBackground( QRectF( -1.5, -1.5, 2, 2 ), transparent, 4, 4 );
    checkBackground( QRectF( 1.1, 1.1, 0.5, 0.5 ), opaque, 4, 4 );

    mapOverlayToScene( view, &overlay, QRectF( 0, 0, 2, 2 ) );
    overlay.setTextBackgroundColor( unchanged );
    overlay.hide();
    window.sampleOverlay( &overlay, &image, 4, 4 );
    require( overlay.textBackgroundColor() == unchanged, "hidden overlay background was changed" );
    overlay.show();
    overlay.clear();
    overlay.setTextBackgroundColor( unchanged );
    window.sampleOverlay( &overlay, &image, 4, 4 );
    require( overlay.textBackgroundColor() == unchanged, "empty overlay background was changed" );
    overlay.setPlainText( "test" );
    overlay.setTextBackgroundColor( unchanged );
    window.sampleOverlay( &overlay, nullptr, 4, 4 );
    require( overlay.textBackgroundColor() == unchanged, "unavailable image changed overlay background" );
    QImage emptyImage;
    window.sampleOverlay( &overlay, &emptyImage, 4, 4 );
    require( overlay.textBackgroundColor() == unchanged, "null image changed overlay background" );
    window.sampleOverlay( nullptr, &image, 4, 4 );
    overlay.hide();

    view->setSceneRect( savedSceneRect );
    view->setTransform( savedTransform );
    window.launchControlPanel();
    auto *xEntry = window.findChild<QLineEdit *>( "xcenEntry" );
    auto *yEntry = window.findChild<QLineEdit *>( "ycenEntry" );
    require( xEntry && yEntry, "view-center entries missing" );
    const auto checkCenter = [&]( float x, float y )
    {
        require( std::abs( window.get_xcen() - x ) < 0.001 && std::abs( window.get_ycen() - y ) < 0.001,
                 "viewport center moved to the wrong scene coordinates" );
    };
    const auto edit = [&]( QLineEdit *entry, const QString &value )
    {
        entry->setText( value );
        require( QMetaObject::invokeMethod( entry, "editingFinished", Qt::DirectConnection ),
                 "could not invoke center entry editingFinished" );
    };
    window.mtxUL_setViewCen( 0.25, 0.625 );
    edit( xEntry, "12" );
    checkCenter( 12, 20 );
    edit( yEntry, "10" );
    checkCenter( 12, 10 );
    for( const QString &invalid : { QString( "invalid" ), QString( "nan" ), QString( "inf" ) } )
    {
        edit( xEntry, invalid );
        edit( yEntry, invalid );
        checkCenter( 12, 10 );
    }
    window.mtxUL_setViewCen( std::numeric_limits<float>::infinity(), 0.5 );
    window.mtxUL_setViewCen( 0.5, std::numeric_limits<float>::quiet_NaN() );
    checkCenter( 12, 10 );
    window.mtxUL_setViewCen( 2.5, -1.5 );
    checkCenter( 80, -48 );
    view->setTransform( QTransform::fromTranslate( 3.58e9, 3.58e9 ) );
    window.mtxUL_setViewCen( 0.5, 0.5 );
    checkCenter( 16, 16 );
    view->setTransform( savedTransform );
    window.mtxUL_setViewCen( 0.5, 0.5 );
}

/// Deliver a real mouse-button event through the graphics viewport's event dispatcher.
void sendMouseButton( rtimvGraphicsView *view,        /**< [in,out] view receiving the mouse event */
                      QEvent::Type type,              /**< [in] press or release event type */
                      const QPoint &position,         /**< [in] viewport position */
                      Qt::MouseButton button,         /**< [in] button being pressed or released */
                      Qt::KeyboardModifiers modifiers /**< [in] keyboard modifiers held for this event */
)
{
    QMouseEvent event( type,
                       QPointF( position ),
                       QPointF( view->viewport()->mapToGlobal( position ) ),
                       button,
                       type == QEvent::MouseButtonPress ? Qt::MouseButtons( button ) : Qt::NoButton,
                       modifiers );
    QApplication::sendEvent( view->viewport(), &event );
}

/// Deliver a key through the focused widget so ordinary Qt propagation reaches the viewer.
void sendViewerKey( int key,                         /**< [in] Qt key code */
                    Qt::KeyboardModifiers modifiers, /**< [in] keyboard modifiers held during the key press */
                    const QString &text              /**< [in] text produced by the key */
)
{
    require( QApplication::focusWidget(), "viewer has no keyboard focus" );
    QKeyEvent press( QEvent::KeyPress, key, modifiers, text );
    QApplication::sendEvent( QApplication::focusWidget(), &press );
    QKeyEvent release( QEvent::KeyRelease, key, modifiers, text );
    QApplication::sendEvent( QApplication::focusWidget(), &release );
}

/// Check that hiding a stats box or disabling a user box clears its readouts.
void checkBoxReadouts( TestWindow &window,     /**< [in,out] viewer owning the boxes */
                       rtimvGraphicsView *view /**< [in] graphics surface with shared readouts */
)
{
    window.toggleStatsBox();
    auto *statsBox = window.m_statsBox;
    emit statsBox->selected( statsBox );
    require( view->userItemSize()->isVisible() && view->userItemMouseCoords()->isVisible(),
             "selecting the stats box did not show its readouts" );

    window.doHideStatsBox();
    emit statsBox->selected( statsBox );
    emit statsBox->moved( statsBox );
    require( !view->userItemSize()->isVisible() && !view->userItemMouseCoords()->isVisible() &&
                 view->userItemMouseCoords()->toPlainText().isEmpty(),
             "hiding the stats box left its readouts behind" );

    auto *userBox = new StretchBox( QRectF( 3, 5, 7, 10 ) );
    window.addInteractiveBox( userBox );
    emit userBox->selected( userBox );
    require( view->userItemMouseCoords()->isVisible(), "selecting the user box did not show its coordinates" );

    emit statsBox->deSelected( statsBox );
    require( view->userItemMouseCoords()->isVisible(), "a stale stats-box event hid the user-box coordinates" );

    userBox->setEnabled( false );
    emit userBox->selected( userBox );
    require( !view->userItemSize()->isVisible() && !view->userItemMouseCoords()->isVisible() &&
                 view->userItemMouseCoords()->toPlainText().isEmpty(),
             "disabling the user box left its readouts behind" );
    window.userBoxRemove( userBox );
}

/// Exercise color-box scaling and disable behavior through the local or remote viewer.
void checkColorBoxAutoscale( TestWindow &window,       /**< [in,out] viewer with the unmasked test image */
                             rtimvGraphicsView *view,  /**< [in,out] viewer graphics surface */
                             const std::string &path,  /**< [in] FITS image to replace */
                             std::vector<float> pixels /**< [in] initial ramp pixels */
)
{
    window.activateWindow();
    view->setFocus( Qt::OtherFocusReason );
    QCoreApplication::processEvents();
    window.autoScale( false );
    require( waitUntil( [&]() { return !window.RTIMV_BASE::autoScale(); } ), "autoscale did not turn off" );

    window.toggleColorBoxOn();
    require( waitUntil( [&]() { return window.minScaleData() == 24 && window.maxScaleData() == 40; } ),
             "opening the color box did not fit its range" );

    const auto brightenImage = [&]()
    {
        for( float &pixel : pixels )
        {
            pixel += 100;
        }
        const auto replacement = path + ".new.fits";
        mx::fits::fitsFile<float> fits;
        fits.write( replacement, pixels.data(), 32, 32, 1 );
        std::filesystem::rename( replacement, path );
    };
    brightenImage();
    require( waitUntil( [&]() { return window.minImageData() == 100; } ), "viewer did not receive the new frame" );
    require( window.minScaleData() == 24 && window.maxScaleData() == 40,
             "new frame changed the color-box limits with autoscale off" );

    window.mtxTry_colorBoxSelected( window.m_colorBox );
    window.dispatchColorBoxRequest();
    sendViewerKey( Qt::Key_L, Qt::ShiftModifier, "L" );
    require( waitUntil( [&]() { return window.stretch() == rtimv::stretch::log; } ), "log stretch did not activate" );
    require( window.minScaleData() == 24 && window.maxScaleData() == 40,
             "selecting the box or switching stretch changed the manual limits" );

    sendViewerKey( Qt::Key_R, Qt::NoModifier, "r" );
    require( waitUntil( [&]() { return window.minScaleData() == 124 && window.maxScaleData() == 140; } ),
             "pressing r did not refresh the color-box limits" );

    window.m_colormode = rtimv::colormode::minmaxglobal;
    window.m_colorBox->moveBy( 3, 0 );
    emit window.m_colorBox->moved( window.m_colorBox );
    require( waitUntil( [&]() { return window.minScaleData() == 127 && window.maxScaleData() == 143; } ),
             "moving the visible box did not refresh its limits with a stale cached color mode" );

    window.autoScale( true );
    require( waitUntil( [&]() { return window.RTIMV_BASE::autoScale(); } ), "autoscale did not turn on" );
    brightenImage();
    require( waitUntil( [&]() { return window.minScaleData() == 227 && window.maxScaleData() == 243; } ),
             "the color-box limits did not follow the new frame with autoscale on" );

    auto *colorBox = window.m_colorBox;
    emit colorBox->selected( colorBox );
    require( view->userItemSize()->isVisible(), "selecting the color box did not show its limits" );

    colorBox->moveBy( 2, 0 );
    emit colorBox->moved( colorBox );
    window.dispatchColorBoxRequest();
    colorBox->moveBy( 1, 0 );
    emit colorBox->moved( colorBox );
    window.mtxUL_colormode( rtimv::colormode::minmaxglobal );

    emit colorBox->selected( colorBox );
    emit colorBox->moved( colorBox );
    window.dispatchColorBoxRequest();
    require( !colorBox->isVisible() && !view->userItemSize()->isVisible() &&
                 view->userItemSize()->toPlainText().isEmpty(),
             "switching away from color-box mode left its readout visible" );

    brightenImage();
    require( waitUntil( [&]() { return window.minScaleData() == 300 && window.maxScaleData() == 362; } ),
             "a pending box move overrode the change to global scaling" );
    require( view->userItemSize()->toPlainText().isEmpty(), "a delayed color-box response restored its readout" );

    checkBoxReadouts( window, view );
}

/// Check the reported middle-click, zoom, Ctrl+C, and zoom sequence with an off-center mouse anchor.
void checkMouseZoomSequence( TestWindow &window,     /**< [in,out] actual local or client viewer */
                             rtimvGraphicsView *view /**< [in,out] viewer graphics surface */
)
{
    window.activateWindow();
    view->setFocus( Qt::OtherFocusReason );
    QCoreApplication::processEvents();
    require( QApplication::focusWidget() == view, "graphics view did not receive keyboard focus" );
    require( view->transformationAnchor() == QGraphicsView::AnchorUnderMouse,
             "mouse-centering test did not exercise the mouse zoom anchor" );
    window.zoomLevel( 1 );
    window.mtxUL_setViewCen( 0.5, 0.5 );
    window.borderWarningLevel( rtimv::warningLevel::warning );
    const QPoint click( view->viewport()->width() * 3 / 8, view->viewport()->height() * 5 / 8 );
    const QPointF clickedScene = view->mapToScene( click );
    int borderFailures = 0;
    const auto checkCenter = [&]( const QPointF &expected, const char *phase )
    {
        // Capture the immediate border before event processing, a new frame, or a warning-provider refresh.
        const QRectF immediateBorder = view->viewportTransform().mapRect( window.warningBorderSceneRect() );
        const QPointF borderError = immediateBorder.center() - QRectF( view->viewport()->rect() ).center();
        const bool immediatelyCentered = std::abs( borderError.x() ) <= 1.0 && std::abs( borderError.y() ) <= 1.0;

        // A later warning-provider response must leave the already-correct border unchanged.
        window.borderWarningLevel( rtimv::warningLevel::warning );
        const QRectF refreshedBorder = view->viewportTransform().mapRect( window.warningBorderSceneRect() );
        const QPointF refreshJump = refreshedBorder.center() - immediateBorder.center();
        const bool stableAfterRefresh = std::abs( refreshJump.x() ) < 0.01 && std::abs( refreshJump.y() ) < 0.01 &&
                                        std::abs( refreshedBorder.width() - immediateBorder.width() ) < 0.01 &&
                                        std::abs( refreshedBorder.height() - immediateBorder.height() ) < 0.01;
        if( !immediatelyCentered || !stableAfterRefresh )
        {
            std::cerr << "warning border failed: " << phase << " immediateViewportError=" << borderError.x() << ','
                      << borderError.y() << " delayedRefreshJump=" << refreshJump.x() << ',' << refreshJump.y() << '\n';
            ++borderFailures;
        }
        QCoreApplication::processEvents();
        const QPointF saved( window.get_xcen(), window.get_ycen() );
        const QPointF displayError =
            QPointF( view->mapFromScene( expected ) ) - QRectF( view->viewport()->rect() ).center();
        if( std::abs( saved.x() - expected.x() ) >= 0.001 || std::abs( saved.y() - expected.y() ) >= 0.001 ||
            std::abs( displayError.x() ) > 1.0 || std::abs( displayError.y() ) > 1.0 )
        {
            std::cerr << "mouse/zoom sequence failed: " << phase << " expected=" << expected.x() << ',' << expected.y()
                      << " saved=" << saved.x() << ',' << saved.y() << " displayError=" << displayError.x() << ','
                      << displayError.y() << '\n';
            require( false, "zoom changed the saved or visible image center" );
        }
    };
    sendMouseButton( view, QEvent::MouseButtonPress, click, Qt::MiddleButton, Qt::NoModifier );
    sendMouseButton( view, QEvent::MouseButtonRelease, click, Qt::MiddleButton, Qt::NoModifier );
    checkCenter( clickedScene, "middle click" );

    const QPoint cursor( view->viewport()->width() * 7 / 8, view->viewport()->height() / 8 );
    const QPoint globalCursor = view->viewport()->mapToGlobal( cursor );
    QCursor::setPos( globalCursor );
    QEnterEvent enter( QPointF( cursor ), QPointF( view->mapFromGlobal( globalCursor ) ), QPointF( globalCursor ) );
    QApplication::sendEvent( view->viewport(), &enter );
    QMouseEvent move(
        QEvent::MouseMove, QPointF( cursor ), QPointF( globalCursor ), Qt::NoButton, Qt::NoButton, Qt::NoModifier );
    QApplication::sendEvent( view->viewport(), &move );
    const auto wheelZoom = [&]()
    {
        const float previousZoom = window.zoomLevel();
        QWheelEvent wheel( QPointF( cursor ),
                           QPointF( globalCursor ),
                           QPoint(),
                           QPoint( 0, 120 ),
                           Qt::NoButton,
                           Qt::NoModifier,
                           Qt::NoScrollPhase,
                           false );
        QApplication::sendEvent( view->viewport(), &wheel );
        require( std::abs( window.zoomLevel() - previousZoom * 1.02f ) < 0.0001,
                 "mouse wheel did not reach the viewer zoom handler" );
    };
    wheelZoom();
    checkCenter( clickedScene, "wheel after middle click" );
    sendViewerKey( Qt::Key_2, Qt::NoModifier, "2" );
    require( window.zoomLevel() == 2, "numeric zoom key did not reach the viewer" );
    checkCenter( clickedScene, "numeric zoom after middle click" );
    sendViewerKey( Qt::Key_C, Qt::ControlModifier, "c" );
    const QPointF imageCenter( window.nx() / 2.0, window.ny() / 2.0 );
    checkCenter( imageCenter, "Ctrl+C" );
    wheelZoom();
    checkCenter( imageCenter, "wheel after Ctrl+C" );
    sendViewerKey( Qt::Key_4, Qt::NoModifier, "4" );
    require( window.zoomLevel() == 4, "second numeric zoom key did not reach the viewer" );
    checkCenter( imageCenter, "numeric zoom after Ctrl+C" );
    window.mtxUL_setViewCen( 0.25, 0.625 );
    const QPointF editedCenter( window.nx() / 4.0, window.ny() * 0.625 );
    checkCenter( editedCenter, "programmatic center" );
    window.resize( 700, 420 );
    checkCenter( editedCenter, "resize after centering" );
    window.resize( 640, 640 );
    checkCenter( editedCenter, "restore viewport size" );
    window.borderWarningLevel( rtimv::warningLevel::normal );
    require( borderFailures == 0, "warning border required a later refresh to follow the viewport" );
}

/// Verify saved and visible mouse centering, including release handling and an open control panel.
void checkMouseCentering( std::vector<std::string> args /**< [in] viewer arguments */ )
{
    std::vector<char *> pointers;
    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }
    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.resize( 640, 640 );
    window.show();
    require(
        waitUntil(
            [&]()
            { return window.connected() && window.nx() == 32 && window.ny() == 32 && !window.getPixmap()->isNull(); } ),
        "viewer did not render the mouse-centering test image" );
    auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
    require( view, "graphics view missing" );
    int centerChanges = 0;
    QObject receiver;
    QObject::connect( view, &rtimvGraphicsView::centerChanged, &receiver, [&]() { ++centerChanges; } );
    int failures = 0;

    for( bool controlPanel : { false, true } )
    {
        if( controlPanel )
        {
            window.launchControlPanel();
            QCoreApplication::processEvents();
        }
        for( float zoom : { 1.0f, 2.0f, 4.0f } )
        {
            for( Qt::MouseButton button : { Qt::MiddleButton, Qt::LeftButton } )
            {
                for( bool nearEdge : { false, true } )
                {
                    window.zoomLevel( zoom );
                    const float initialCenter = nearEdge ? 0.5f / zoom : 0.5f;
                    window.mtxUL_setViewCen( initialCenter, initialCenter );
                    QCoreApplication::processEvents();
                    const QPoint position =
                        nearEdge ? QPoint( view->viewport()->width() / 16, view->viewport()->height() / 16 )
                                 : QPoint( view->viewport()->width() * 3 / 8, view->viewport()->height() * 5 / 8 );
                    const QPointF clickedScene = view->mapToScene( position );
                    const Qt::KeyboardModifiers modifiers =
                        button == Qt::LeftButton ? Qt::ControlModifier : Qt::NoModifier;
                    centerChanges = 0;

                    const auto checkCentered = [&]( const char *phase )
                    {
                        const QPointF savedCenter( window.get_xcen(), window.get_ycen() );
                        const QPointF visiblePosition = view->mapFromScene( clickedScene );
                        const QPointF viewportCenter = QRectF( view->viewport()->rect() ).center();
                        const QPointF displayError = visiblePosition - viewportCenter;
                        if( std::abs( savedCenter.x() - clickedScene.x() ) >= 0.001 ||
                            std::abs( savedCenter.y() - clickedScene.y() ) >= 0.001 ||
                            std::abs( displayError.x() ) > 1.0 || std::abs( displayError.y() ) > 1.0 ||
                            centerChanges != 1 )
                        {
                            std::cerr << "mouse centering failed: zoom=" << zoom << " panel=" << controlPanel
                                      << " edge=" << nearEdge
                                      << " button=" << ( button == Qt::MiddleButton ? "middle" : "ctrl-left" )
                                      << " phase=" << phase << " clickedScene=" << clickedScene.x() << ','
                                      << clickedScene.y() << " savedCenter=" << savedCenter.x() << ','
                                      << savedCenter.y() << " displayError=" << displayError.x() << ','
                                      << displayError.y() << " centerSignals=" << centerChanges << '\n';
                            ++failures;
                        }
                    };

                    sendMouseButton( view, QEvent::MouseButtonPress, position, button, modifiers );
                    checkCentered( "press" );
                    sendMouseButton( view, QEvent::MouseButtonRelease, position, button, modifiers );
                    checkCentered( "release" );

                    if( controlPanel && zoom == 2.0f && button == Qt::MiddleButton && !nearEdge )
                    {
                        window.resize( 700, 420 );
                        QCoreApplication::processEvents();
                        checkCentered( "rectangular resize" );
                        window.zoomLevel( 4 );
                        QCoreApplication::processEvents();
                        checkCentered( "zoom after resize" );
                        window.resize( 640, 640 );
                        QCoreApplication::processEvents();
                    }

                    const QPointF savedCenter( window.get_xcen(), window.get_ycen() );
                    const QPointF savedPosition = view->mapToScene( position );
                    centerChanges = 0;
                    sendMouseButton( view, QEvent::MouseButtonPress, position, Qt::LeftButton, Qt::NoModifier );
                    sendMouseButton( view, QEvent::MouseButtonRelease, position, Qt::LeftButton, Qt::NoModifier );
                    require( centerChanges == 0 && QPointF( window.get_xcen(), window.get_ycen() ) == savedCenter &&
                                 view->mapToScene( position ) == savedPosition,
                             "ordinary left click changed the viewport center" );
                }
            }
        }
        checkMouseZoomSequence( window, view );
    }
    require( failures == 0, "mouse clicks did not center the clicked image point exactly once" );
}

/// Check known full-image or masked values for the 32x32 gradient fixture.
void checkValues( const rtimv::globalStatsState &stats, /**< [in] measured global statistics */
                  bool applyMask,                       /**< [in] whether image processing applies the mask */
                  bool useMask                          /**< [in] whether statistical selection uses the mask */
)
{
    require( stats.m_status == rtimv::globalStatsStatus::valid && stats.m_useMask == useMask,
             "global statistics have the wrong selection policy" );
    if( useMask )
    {
        require( stats.m_count == 305 && stats.m_min == 18 && stats.m_max == 46 && stats.m_mean == 32 &&
                     stats.m_median == 32,
                 "incorrect mask-selected statistics" );
    }
    else
    {
        require( stats.m_count == 1024 && stats.m_min == 0 && stats.m_max == ( applyMask ? 46 : 62 ) &&
                     stats.m_mean == ( applyMask ? 9.53125f : 31 ) && stats.m_median == ( applyMask ? 0 : 31 ),
                 "incorrect whole-image statistics" );
    }
}

/// Check the configured display color on an asymmetric mask and distinguish it from a real zero.
void checkMaskColor( std::vector<std::string> args, /**< [in] viewer arguments */
                     QColor configuredColor         /**< [in] expected override, or invalid for the window color */
)
{
    std::vector<char *> pointers;
    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }
    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.show();
    require( waitUntil( [&]() { return window.connected() && window.getPixmap()->size() == QSize( 13, 9 ); } ),
             "viewer did not render the mask-color fixture" );

    window.launchControlPanel();
    const auto *panel = window.findChild<rtimvControlPanel *>();
    require( panel, "control panel missing" );
    const auto expected = [&]()
    { return configuredColor.isValid() ? configuredColor : panel->palette().color( QPalette::Window ); };
    QImage rendered = window.getPixmap()->toImage();
    require( rendered.pixelColor( 1, 8 ) == expected(), "masked pixel did not have the expected display color" );
    require( rendered.pixelColor( 0, 8 ) != expected(), "an unmasked zero acquired the mask color" );
    require( rendered.pixelColor( 2, 8 ) != expected(), "a weighted pixel acquired the mask color" );
    require( rendered.pixelColor( 1, 0 ) != expected(), "the display mask was flipped vertically" );

    const QPalette original = QApplication::palette();
    const QColor newWindowColor( "#451351" );
    QPalette updated = original;
    updated.setColor( QPalette::Window, newWindowColor );
    QApplication::setPalette( updated );
    const bool colorSettled = waitUntil(
        [&]()
        {
            return panel->palette().color( QPalette::Window ) == newWindowColor &&
                   window.getPixmap()->toImage().pixelColor( 1, 8 ) == expected();
        } );
    QApplication::setPalette( original );
    require( colorSettled, "masked pixels handled a palette change incorrectly" );

    window.setApplyMask( false );
    require(
        waitUntil( [&]()
                   { return !window.applyMask() && window.getPixmap()->toImage().pixelColor( 1, 8 ) != expected(); } ),
        "disabling masking left the mask color visible" );
    window.setApplyMask( true );
    require(
        waitUntil( [&]()
                   { return window.applyMask() && window.getPixmap()->toImage().pixelColor( 1, 8 ) == expected(); } ),
        "re-enabling masking did not restore the mask color" );
}

/// Verify an adaptive color against a known stretched palette distribution.
void checkAdaptiveMaskColor( std::vector<std::string> args, /**< [in] viewer arguments */
                             int expected                   /**< [in] expected channel value in the grey palette */
)
{
    std::vector<char *> pointers;
    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }
    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.show();
    require( waitUntil( [&]() { return window.connected() && window.getPixmap()->size() == QSize( 13, 9 ); } ),
             "viewer did not render the adaptive mask-color fixture" );
    require( window.getPixmap()->toImage().pixelColor( 12, 8 ) == QColor( expected, expected, expected ),
             "masked pixel did not have the expected adaptive color" );

    window.mtxUL_load_colorbar( rtimv::colorbar::red, true );
    require(
        waitUntil( [&]() { return window.getPixmap()->toImage().pixelColor( 12, 8 ) == QColor( expected, 0, 0 ); } ),
        "adaptive mask color did not follow recoloring" );
}

/// Expected display scale for the first rendered frame.
struct startupScale
{
    /// Expected autoscale state.
    bool m_autoscale;

    /// Expected lower limit.
    float m_min;

    /// Expected upper limit.
    float m_max;
};

/// Verify configured startup state through the real viewer and, when applicable, its remote backend.
void checkStartup( std::vector<std::string> args,         /**< [in] viewer arguments */
                   bool enabled,                          /**< [in] expected global-statistics mode */
                   bool applyMask,                        /**< [in] expected ordinary masking mode */
                   bool useMask,                          /**< [in] expected statistical mask-selection policy */
                   std::optional<startupScale> scale = {} /**< [in] expected scale when tested */
)
{
    std::vector<char *> pointers;
    for( auto &arg : args )
    {
        pointers.push_back( arg.data() );
    }
    pointers.push_back( nullptr );
    TestWindow window( static_cast<int>( args.size() ), pointers.data() );
    window.show();
    require( waitUntil(
                 [&]()
                 {
                     const auto stats = window.globalStats();
                     return window.connected() && window.nx() == 32 && window.ny() == 32 &&
                            !window.getPixmap()->isNull() && stats.m_enabled == enabled && stats.m_useMask == useMask &&
                            window.applyMask() == applyMask && !window.globalStatsPending() &&
                            ( !enabled || stats.m_status == rtimv::globalStatsStatus::valid );
                 } ),
             "configured global-statistics startup state did not settle" );
    if( scale )
    {
        require( window.minScaleData() == scale->m_min && window.maxScaleData() == scale->m_max,
                 "first frame did not use the expected startup scale limits" );
        require( window.RTIMV_BASE::autoScale() == scale->m_autoscale,
                 "startup autoscale precedence was not reflected in the viewer" );
        const auto expectedMode = scale->m_autoscale ? rtimv::colormode::minmaxglobal : rtimv::colormode::user;
        require( window.colormode() == expectedMode, "first frame did not use the expected color scale mode" );
    }
    window.launchControlPanel();
    auto *check = window.findChild<QCheckBox *>( "globalStatsCheck" );
    auto *maskCheck = window.findChild<QCheckBox *>( "globalStatsMaskCheck" );
    auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
    require( check && check->isChecked() == enabled && window.globalStatsRequested() == enabled,
             "startup checkbox did not reflect configured mode" );
    require( maskCheck && maskCheck->isChecked() == useMask && window.globalStatsUseMaskRequested() == useMask,
             "startup mask checkbox did not reflect configured selection" );
    require( view && view->globalStatsText()->isVisible() == enabled, "startup overlay visibility is incorrect" );

    if( enabled )
    {
        checkValues( window.globalStats(), applyMask, useMask );
    }

    bool pixelReceived = false;
    float pixel = -1;
    QObject receiver;
    QObject::connect( window.m_foundation,
                      &rtimvBaseObject::pixelValueUpdated,
                      &receiver,
                      [&]( uint32_t x, uint32_t y, float value, bool valid )
                      {
                          if( x == 31 && y == 0 && valid )
                          {
                              pixel = value;
                              pixelReceived = true;
                          }
                      } );
    window.requestPixelValue( 31, 0 );
    require( waitUntil( [&]() { return pixelReceived; } ), "could not read a pixel outside the mask" );
    require( pixel == ( applyMask ? 0 : 31 ), "configured masking did not affect the processed pixels correctly" );
}

/// Check image key and plane metadata through a plugin bound to a real viewer.
void checkImageState( std::vector<std::string> args, /**< [in] Viewer arguments. */
                      const QTemporaryDir &directory /**< [in] FITS fixture directory. */
)
{
    using rtimv::imageState;
    const std::filesystem::path fixtureDir = directory.path().toStdString();
#ifdef RTIMV_GRPC
    // Relative keys resolve on the server, which runs in the fixture directory.
    const auto sourceDir = fixtureDir;
#else
    const auto sourceDir = std::filesystem::current_path();
#endif
    const auto key = [&]( const std::filesystem::path &path ) { return path.lexically_relative( sourceDir ).string(); };

    const auto cube = fixtureDir / "cube.fits";
    const auto dark = fixtureDir / "dark.fits";
    const auto mask = fixtureDir / "mask.fits";
    const auto sat = fixtureDir / "sat.fits";
    const auto frames = fixtureDir / "frames";
    std::filesystem::create_directory( frames );

    mx::fits::fitsFile<float> fits;
    std::vector<float> pixels( 32 * 32 * 3, 1 );
    std::fill( pixels.begin() + 32 * 32 * 2, pixels.end(), 3 );
    fits.write( cube.string(), pixels.data(), 32, 32, 3 );
    fits.write( dark.string(), pixels.data(), 32, 32, 1 );
    fits.write( sat.string(), pixels.data(), 32, 32, 1 );
    fits.write( ( frames / "a.fits" ).string(), pixels.data(), 32, 32, 1 );
    fits.write( ( frames / "b.fits" ).string(), pixels.data(), 32, 32, 1 );

    args[1] = "--image.key=" + key( cube );
    args[2] = "--mask.key=" + key( mask );
    args.push_back( "--dark.key=" + key( dark ) );
    args.push_back( "--satMask.key=" + key( sat ) );

    ImageStatePlugin plugin;
    for( const auto &mainPath : { cube, frames } )
    {
        const bool isDirectory = mainPath == frames;
        const auto mainKey = key( mainPath ) + ( isDirectory ? "/" : "" );
        args[1] = "--image.key=" + mainKey;
        std::vector<char *> pointers;
        for( auto &arg : args )
        {
            pointers.push_back( arg.data() );
        }
        pointers.push_back( nullptr );
        TestWindow window( static_cast<int>( args.size() ), pointers.data() );
        require( window.loadPlugin( &plugin ) == 0, "image state plugin did not attach" );
        require( plugin.m_attachmentState.m_sources[imageState::main].m_key == mainKey &&
                     plugin.m_attachmentState.m_cube.m_planeCount == 0,
                 "plugin did not receive image keys before its first frame" );

        const uint32_t planeCount = isDirectory ? 2 : 3;
        require( waitUntil( [&]() { return plugin.imageState().m_cube.m_planeCount == planeCount; } ),
                 "plugin did not receive the displayed cube depth" );
        const auto state = plugin.imageState();
        const std::array<std::filesystem::path, 4> paths{ mainPath, dark, mask, sat };
        for( size_t i = 0; i < paths.size(); ++i )
        {
            const auto &source = state.m_sources[i];
            const bool directoryKey = i == imageState::main && isDirectory;
            require( source.m_key == key( paths[i] ) + ( directoryKey ? "/" : "" ), "wrong plugin image key" );
            const auto expected =
                directoryKey ? frames / ( state.m_cube.m_plane == 0 ? "a.fits" : "b.fits" ) : paths[i];
            require( std::filesystem::path( source.m_fitsPath ).is_absolute() &&
                         std::filesystem::equivalent( source.m_fitsPath, expected ),
                     "plugin FITS path did not identify the displayed file" );
        }

        if( isDirectory )
        {
            require( waitUntil( [&]() { return plugin.imageState().m_cube.m_plane != state.m_cube.m_plane; } ),
                     "directory cube did not advance" );
            const auto next = plugin.imageState();
            const auto expected = frames / ( next.m_cube.m_plane == 0 ? "a.fits" : "b.fits" );
            require( std::filesystem::equivalent( next.m_sources[imageState::main].m_fitsPath, expected ),
                     "directory path did not advance with its displayed plane" );
            require( next.m_cube.m_playbackFPS > 0, "directory cube playback was reported paused" );
        }
        else
        {
            require( state.m_cube.m_plane == 0 && state.m_cube.m_playbackFPS == 0,
                     "FITS cube did not start paused on its first plane" );
            window.cubeFrame( 2 );
            require( plugin.imageState().m_cube.m_plane == 0, "plugin reported a requested plane before rendering" );
            require( waitUntil( [&]() { return plugin.imageState().m_cube.m_plane == 2; } ),
                     "plugin did not report the newly displayed plane" );
            require( window.maxImageData() == 2, "plugin plane did not match the processed pixels" );
            window.cubeDir( -1 );
            require( waitUntil( [&]() { return plugin.imageState().m_cube.m_direction == -1; } ),
                     "plugin did not report direction changes while paused" );
            window.cubeMode( true );
            require( plugin.imageState().m_cube.m_playbackFPS > 0, "plugin did not report live cube playback" );
            window.cubeMode( false );
            require( plugin.imageState().m_cube.m_playbackFPS == 0, "plugin did not report paused cube playback" );

            const auto replacement = fixtureDir / "replacement.fits";
            fits.write( replacement.string(), pixels.data(), 32, 32, 1 );
            std::filesystem::rename( replacement, cube );
            require( waitUntil( [&]() { return plugin.imageState().m_cube.m_planeCount == 1; } ),
                     "plugin did not receive the replacement image's depth" );
            require( plugin.imageState().m_cube.m_plane == 0, "replacement image retained the old cube plane" );
        }
    }

    require( plugin.imageState().m_cube.m_planeCount == 0, "plugin retained image state after viewer destruction" );
}

} // namespace

/// Exercise the real GUI with local or remote processing.
int main( int argc /**< [in] argument count */, char **argv /**< [in] arguments */ )
{
    QApplication app( argc, argv );
    QTemporaryDir directory;
    QProcess serverProcess;
    int result = 0;
    try
    {
        require( directory.isValid(), "could not create FITS fixture directory" );
        std::vector<float> pixels( 32 * 32 );
        std::vector<float> mask( pixels.size(), 0 );
        for( int y = 0; y < 32; ++y )
        {
            for( int x = 0; x < 32; ++x )
            {
                pixels[y * 32 + x] = x + y;
                mask[y * 32 + x] = ( x - 16 ) * ( x - 16 ) + ( y - 16 ) * ( y - 16 ) < 100;
            }
        }
        const auto imagePath = directory.filePath( "image.fits" ).toStdString();
        const auto maskPath = directory.filePath( "mask.fits" ).toStdString();
        mx::fits::fitsFile<float> fits;
        fits.write( imagePath, pixels.data(), 32, 32, 1 );
        fits.write( maskPath, mask.data(), 32, 32, 1 );
        std::vector<std::string> args{
            "global-stats-test", "--image.key=" + imagePath, "--mask.key=" + maskPath, "--mzmq.always=false" };
        const bool startupTests = qEnvironmentVariableIsSet( "RTIMV_TEST_GLOBAL_STARTUP" );
        const bool viewportTests = qEnvironmentVariableIsSet( "RTIMV_TEST_VIEWPORT_BOUNDS" );
        const bool mouseCenterTests = qEnvironmentVariableIsSet( "RTIMV_TEST_MOUSE_CENTER" );
        const bool colorBoxTests = qEnvironmentVariableIsSet( "RTIMV_TEST_COLOR_BOX" );
        const bool imageStateTests = qEnvironmentVariableIsSet( "RTIMV_TEST_IMAGE_STATE" );
        const QString valueDisplayPlugin = qEnvironmentVariable( "RTIMV_TEST_VALUE_DISPLAY_PLUGIN" );
        float defaultScaleMin = 0;
#ifdef RTIMV_GRPC
        require( argc > 1, "server executable path missing" );
        int port = 0;
        grpc::ServerBuilder builder;
        remote_rtimv::rtimv::Service temporaryService;
        builder.AddListeningPort( "127.0.0.1:0", grpc::InsecureServerCredentials(), &port );
        builder.RegisterService( &temporaryService );
        auto reservation = builder.BuildAndStart();
        require( reservation && port, "could not reserve test port" );
        reservation->Shutdown();
        reservation.reset();
        QStringList serverArgs{ "--server.address=127.0.0.1", "--server.port=" + QString::number( port ) };
        if( startupTests )
        {
            serverArgs.push_back( "--stats.global=true" );
            serverArgs.push_back( "--stats.mask=true" );
            serverArgs.push_back( "--mask=false" );
            serverArgs.push_back( "--scale.min=-4e-7" );
            serverArgs.push_back( "--scale.max=100" );
            defaultScaleMin = -4e-7f;
        }
        if( imageStateTests )
        {
            serverProcess.setWorkingDirectory( directory.path() );
        }
        serverProcess.start( argv[1], serverArgs );
        require( serverProcess.waitForStarted(), "could not start rtimvServer" );
        args.push_back( "--server=127.0.0.1" );
        args.push_back( "--port=" + std::to_string( port ) );
#endif
        if( imageStateTests )
        {
            checkImageState( args, directory );
        }
        else if( !valueDisplayPlugin.isEmpty() )
        {
            checkValueDisplay( args, valueDisplayPlugin );
        }
        else if( mouseCenterTests )
        {
            checkMouseCentering( args );
        }
        else if( viewportTests )
        {
            checkViewportBounds( args );
        }
        else if( colorBoxTests )
        {
            args.push_back( "--mask=false" );
            std::vector<char *> pointers;
            for( auto &arg : args )
            {
                pointers.push_back( arg.data() );
            }
            pointers.push_back( nullptr );
            TestWindow window( static_cast<int>( args.size() ), pointers.data() );
            window.show();
            require( waitUntil( [&]() { return window.connected() && window.getPixmap()->size() == QSize( 32, 32 ); } ),
                     "viewer did not render the color-box fixture" );
            auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
            require( view, "graphics view missing" );
            checkColorBoxAutoscale( window, view, imagePath, pixels );
#ifndef RTIMV_GRPC
            window.launchControlPanel();
            auto *panel = window.findChild<rtimvControlPanel *>();
            require( panel, "control panel missing" );

            const float flatValue = std::numeric_limits<float>::max();
            std::fill( pixels.begin(), pixels.end(), flatValue );
            const auto replacement = imagePath + ".new.fits";
            fits.write( replacement, pixels.data(), 32, 32, 1 );
            std::filesystem::rename( replacement, imagePath );
            require(
                waitUntil( [&]() { return window.maxImageData() == flatValue && window.minImageData() == flatValue; } ),
                "viewer did not load the uniform high-value image" );

            panel->update_panel();
            panel->updateMouseCoords( 1, 1, flatValue );
            auto *pixel = panel->findChild<QLabel *>( "TextPixelVal" );
            auto *maximum = panel->findChild<QLineEdit *>( "maxdatEntry" );
            auto *slider = panel->findChild<QSlider *>( "maxdatSlider" );
            require( pixel && pixel->text().toFloat() == flatValue, "pixel readout lost a large finite value" );
            require( maximum && maximum->text().toFloat() == flatValue, "scale readout lost a large finite value" );
            require( slider && slider->sliderPosition() == slider->minimum(),
                     "flat image left the scale slider out of range" );
#endif
        }
        else if( startupTests )
        {
            const QString configPath = directory.filePath( "startup.conf" );
            QFile configFile( configPath );
            require( configFile.open( QIODevice::WriteOnly ), "could not create startup configuration" );
            configFile.write( "mask=false\nautoscale=false\n[scale]\nmin=-10\nmax=55\n[stats]\nglobal=true\n" );
            configFile.close();
            auto configuredArgs = args;
            configuredArgs.push_back( "-c" );
            configuredArgs.push_back( configPath.toStdString() );
            checkStartup( configuredArgs, true, false, true, startupScale{ false, -10, 55 } );

            auto overrideArgs = configuredArgs;
            overrideArgs.push_back( "--stats.global=false" );
            overrideArgs.push_back( "--mask=true" );
            overrideArgs.push_back( "--stats.mask=false" );
            overrideArgs.push_back( "--scale.min=-20" );
            overrideArgs.push_back( "--scale.max=70" );
            checkStartup( overrideArgs, false, true, false, startupScale{ false, -20, 70 } );

            require( configFile.open( QIODevice::WriteOnly | QIODevice::Truncate ),
                     "could not replace startup configuration" );
            configFile.write( "mask=true\n[scale]\nmax=55\n[stats]\nglobal=false\nmask=false\n" );
            configFile.close();
            checkStartup( configuredArgs, false, true, false, startupScale{ false, defaultScaleMin, 55 } );
            configuredArgs.push_back( "--stats.global=true" );
            configuredArgs.push_back( "--mask=false" );
            configuredArgs.push_back( "--stats.mask=true" );
            configuredArgs.push_back( "--autoscale=true" );
            checkStartup( configuredArgs, true, false, true, startupScale{ true, 0, 62 } );
#ifdef RTIMV_GRPC
            checkStartup( args, true, false, true, startupScale{ false, defaultScaleMin, 100 } );
            auto policyOverride = args;
            policyOverride.push_back( "--stats.mask=false" );
            checkStartup( policyOverride, true, false, false );
            auto enabledOverride = args;
            enabledOverride.push_back( "--stats.global=false" );
            checkStartup( enabledOverride, false, false, true );
#endif
        }
        else
        {
            const auto colorImagePath = directory.filePath( "mask-color-image.fits" ).toStdString();
            const auto colorMaskPath = directory.filePath( "mask-color-mask.fits" ).toStdString();
            std::vector<float> colorPixels( 13 * 9, 80.0f );
            std::vector<float> colorMask( colorPixels.size(), 1.0f );
            colorPixels[0] = 0.0f;
            colorMask[1] = 0.0f;
            colorMask[2] = 0.5f;
            fits.write( colorImagePath, colorPixels.data(), 13, 9, 1 );
            fits.write( colorMaskPath, colorMask.data(), 13, 9, 1 );
            auto colorArgs = args;
            colorArgs[1] = "--image.key=" + colorImagePath;
            colorArgs[2] = "--mask.key=" + colorMaskPath;
            const QPalette originalPalette = QApplication::palette();
            QPalette testPalette = originalPalette;
            testPalette.setColor( QPalette::Window, QColor( "#283B56" ) );
            QApplication::setPalette( testPalette );
            checkMaskColor( colorArgs, QColor() );

            QFile maskConfig( directory.filePath( "mask-color.conf" ) );
            require( maskConfig.open( QIODevice::WriteOnly ), "could not write mask-color configuration" );
            maskConfig.write( "[mask]\ncolor=#305070\n" );
            maskConfig.close();
            colorArgs.push_back( "-c" );
            colorArgs.push_back( maskConfig.fileName().toStdString() );
            checkMaskColor( colorArgs, QColor( "#305070" ) );
            colorArgs.push_back( "--mask.color=magenta" );
            checkMaskColor( colorArgs, QColor( "magenta" ) );
            QApplication::setPalette( originalPalette );

            const std::vector<float> eligible{ 0, 0, 0, 64, 96, 128, 192, 255, 255 };
            colorPixels.assign( colorPixels.size(), 80.0f );
            colorMask.assign( colorMask.size(), 0.0f );
            std::copy( eligible.begin(), eligible.end(), colorPixels.begin() );
            std::fill_n( colorMask.begin(), eligible.size(), 1.0f );
            colorPixels[9] = std::numeric_limits<float>::quiet_NaN();
            colorMask[9] = 1.0f;
            const auto adaptiveImagePath = directory.filePath( "adaptive-color-image.fits" ).toStdString();
            const auto adaptiveMaskPath = directory.filePath( "adaptive-color-mask.fits" ).toStdString();
            fits.write( adaptiveImagePath, colorPixels.data(), 13, 9, 1 );
            fits.write( adaptiveMaskPath, colorMask.data(), 13, 9, 1 );
            auto adaptiveArgs = args;
            adaptiveArgs[1] = "--image.key=" + adaptiveImagePath;
            adaptiveArgs[2] = "--mask.key=" + adaptiveMaskPath;
            adaptiveArgs.push_back( "--colorbar=grey" );
            adaptiveArgs.push_back( "--mask.color=mean" );
            checkAdaptiveMaskColor( adaptiveArgs, 110 );
            adaptiveArgs.back() = "--mask.color=median";
            checkAdaptiveMaskColor( adaptiveArgs, 96 );
            adaptiveArgs.back() = "--mask.color=mode";
            checkAdaptiveMaskColor( adaptiveArgs, 0 );

            auto unmaskedArgs = args;
            unmaskedArgs.push_back( "--mask=false" );
            unmaskedArgs.push_back( "--stats.global=true" );
            unmaskedArgs.push_back( "--stats.mask=false" );
            checkStartup( unmaskedArgs, true, false, false );
            auto noMaskArgs = unmaskedArgs;
            noMaskArgs.erase( std::remove( noMaskArgs.begin(), noMaskArgs.end(), "--mask.key=" + maskPath ),
                              noMaskArgs.end() );
            checkStartup( noMaskArgs, true, false, false );

            std::vector<char *> pointers;
            for( auto &arg : args )
            {
                pointers.push_back( arg.data() );
            }
            pointers.push_back( nullptr );
            rtimvMainWindow window( static_cast<int>( args.size() ), pointers.data() );
            window.resize( 640, 640 );
            window.show();
            require( waitUntil( [&]() { return window.connected() && window.nx() == 32 && window.ny() == 32; } ),
                     "viewer did not receive the FITS image" );
            require( window.applyMask(), "supplying a mask should enable masking by default" );
            auto *view = window.findChild<rtimvGraphicsView *>( "graphicsView" );
            require( view, "graphics view missing" );
            window.launchControlPanel();
            auto *check = window.findChild<QCheckBox *>( "globalStatsCheck" );
            auto *maskCheck = window.findChild<QCheckBox *>( "globalStatsMaskCheck" );
            require( check, "global-statistics checkbox missing" );
            require( maskCheck && maskCheck->isChecked(), "mask selection should default on" );
            require( !check->isChecked() && !window.globalStatsRequested(), "global stats should default off" );
            check->setChecked( true );
            require( waitUntil(
                         [&]()
                         {
                             return window.globalStats().m_status == rtimv::globalStatsStatus::valid &&
                                    !window.globalStatsPending();
                         } ),
                     "static image did not publish global stats" );
            checkValues( window.globalStats(), true, true );
            maskCheck->setChecked( false );
            require( waitUntil( [&]() { return !window.globalStats().m_useMask && !window.globalStatsPending(); } ),
                     "Use mask did not restore whole-image statistics" );
            checkValues( window.globalStats(), true, false );
            maskCheck->setChecked( true );
            require( waitUntil( [&]() { return window.globalStats().m_useMask && !window.globalStatsPending(); } ),
                     "mask selection did not settle" );
            window.updateGlobalStatsOverlay();
            require( view->globalStatsText()->isVisible() &&
                         view->globalStatsText()->toPlainText().contains( "median:" ),
                     "global-statistics readout missing" );
            require( view->globalStatsText()->toPlainText().startsWith( "\nmin:" ) &&
                         view->globalStatsText()->document()->blockCount() == 5,
                     "readout heading was not replaced by one blank line" );
            const auto firstBlock = view->globalStatsText()->document()->firstBlock();
            require( firstBlock.layout()->boundingRect().height() ==
                         firstBlock.next().layout()->boundingRect().height(),
                     "blank heading line lost its original height" );
            const auto initial = window.globalStats();
            require( initial.m_count > 0 && initial.m_count < pixels.size(), "circular mask was not selected" );

            view->mouseCoords()->setPlainText( "pointer coordinates" );
            view->mouseCoords()->setGeometry( 6, 6, 200, 36 );
            view->mouseCoords()->show();
            window.updateGlobalStatsOverlay();
            require( !view->globalStatsText()->geometry().intersects( view->mouseCoords()->geometry() ),
                     "pointer coordinates overlap the global readout" );

            window.toggleStatsBox();
            require( waitUntil( [&]() { return view->statsBoxText()->isVisible(); } ), "box readout missing" );
            window.updateGlobalStatsOverlay();
            require( !view->globalStatsText()->geometry().intersects( view->statsBoxText()->geometry() ),
                     "global and box readouts overlap" );
            window.zoomLevel( 2 );
            window.resize( 420, 420 );
            QCoreApplication::processEvents();
            window.updateGlobalStatsOverlay();
            require( view->viewport()->rect().contains( view->globalStatsText()->geometry() ),
                     "global readout left viewport" );
            require( !view->globalStatsText()->geometry().intersects( view->statsBoxText()->geometry() ),
                     "readouts overlap after zoom/resize" );
            window.doHideStatsBox();
            require( view->globalStatsText()->isVisible() && window.globalStatsRequested(),
                     "box toggle hid global stats" );
            window.applyMask( false );
            require( waitUntil( [&]() { return !window.applyMask(); } ), "mask application toggle did not settle" );
            require( window.globalStats().m_count == initial.m_count && window.globalStats().m_mean == initial.m_mean,
                     "unfiltered mask application changed selected measurements" );
            window.resize( 640, 640 );
            window.zoomLevel( 1 );
            window.toggleStatsBox();
            QCoreApplication::processEvents();
            window.updateGlobalStatsOverlay();
            const QString screenshot = qEnvironmentVariable( "RTIMV_TEST_SCREENSHOT" );
            if( !screenshot.isEmpty() )
            {
                window.grab().save( screenshot );
                auto *panel = window.findChild<rtimvControlPanel *>();
                panel->findChild<QTabWidget *>( "tabWidget" )
                    ->setCurrentWidget( panel->findChild<QWidget *>( "tabSetup" ) );
                panel->grab().save( screenshot + "-controls.png" );
            }
            check->setChecked( false );
            require( waitUntil( [&]() { return !window.globalStats().m_enabled && !window.globalStatsPending(); } ),
                     "disable did not settle" );
            require( !view->globalStatsText()->isVisible() && view->statsBoxText()->isVisible(),
                     "disabling global stats affected box statistics" );
            maskCheck->setChecked( false );
            require( waitUntil( [&]() { return !window.globalStats().m_useMask && !window.globalStatsPending(); } ) &&
                         !window.globalStatsRequested() && !view->globalStatsText()->isVisible(),
                     "changing selection enabled the disabled readout" );
        }
    }
    catch( const std::exception &error )
    {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    if( serverProcess.state() != QProcess::NotRunning )
    {
        serverProcess.terminate();
        if( !serverProcess.waitForFinished( 1000 ) )
        {
            serverProcess.kill();
            serverProcess.waitForFinished( 1000 );
        }
        if( result )
        {
            std::cerr << serverProcess.readAllStandardError().toStdString();
        }
    }
    return result;
}

#include "rtimvGlobalStats_gui_test.moc"
