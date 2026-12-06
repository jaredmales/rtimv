/** \file rtimvBase_globalStats_test.cpp
 * \brief Exercise statistics, indexed rendering, and input lifecycle through rtimvBase.
 */

#include <QCoreApplication>

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

#include "rtimvBase.hpp"

namespace
{

/// Require a condition independently of NDEBUG.
void require( bool condition /**< [in] required condition */, const char *message /**< [in] failure diagnostic */
)
{
    if( !condition )
        throw std::runtime_error( message );
}

/// Controllable image source, including validity changes without a new-frame notification.
class TestImage : public rtimvImage
{
  public:
    /// Construct an image using the backend's raw-data mutex.
    explicit TestImage( std::mutex *mutex /**< [in] shared raw-data lock */ );

    /// Source width.
    uint32_t m_width{ 2 };

    /// Source height.
    uint32_t m_height{ 2 };

    /// Current source validity.
    bool m_valid{ true };

    /// Update code returned once by update().
    int m_update{ RTIMVIMAGE_NOUPDATE };

    /// Row-major source pixels.
    std::vector<float> m_pixels{ 1, 100, 3, 200 };

    /// Set an unused source key.
    int imageKey( const std::string &key /**< [in] unused key */ ) override;

    /// Get a synthetic source key.
    std::string imageKey() override;

    /// Get a synthetic source name.
    std::string imageName() override;

    /// Ignore the display timeout.
    void timeout( int value /**< [in] unused timeout */ ) override;

    /// Get source width.
    uint32_t nx() override;

    /// Get source height.
    uint32_t ny() override;

    /// Get source depth.
    uint32_t nz() override;

    /// Get the current frame.
    uint32_t imageNo() override;

    /// Get acquisition time.
    double imageTime() override;

    /// Consume the next update notification.
    int update() override;

    /// Invalidate the source without emitting a new frame.
    void detach() override;

    /// Get current validity.
    bool valid() override;

    /// Read a source pixel with bounds checking.
    float pixel( size_t index /**< [in] row-major index */ ) override;

    /// Get the synthetic frame rate.
    float fpsEst() override;

    /// Get the source sample size.
    size_t bytesPerPixel() override;
};

TestImage::TestImage( std::mutex *mutex ) : rtimvImage( mutex )
{
}

int TestImage::imageKey( const std::string &key )
{
    static_cast<void>( key );
    return 0;
}

std::string TestImage::imageKey()
{
    return "test";
}

std::string TestImage::imageName()
{
    return "test";
}

void TestImage::timeout( int value )
{
    static_cast<void>( value );
}

uint32_t TestImage::nx()
{
    return m_width;
}

uint32_t TestImage::ny()
{
    return m_height;
}

uint32_t TestImage::nz()
{
    return 1;
}

uint32_t TestImage::imageNo()
{
    return 0;
}

double TestImage::imageTime()
{
    return 0;
}

int TestImage::update()
{
    const int result = m_update;
    m_update = RTIMVIMAGE_NOUPDATE;
    return result;
}

void TestImage::detach()
{
    m_valid = false;
}

bool TestImage::valid()
{
    return m_valid;
}

float TestImage::pixel( size_t index )
{
    return m_pixels.at( index );
}

float TestImage::fpsEst()
{
    return 0;
}

size_t TestImage::bytesPerPixel()
{
    return sizeof( float );
}

/// Backend with real processing and no GUI hooks.
class TestBase : public rtimvBase
{
  public:
    /// Install synthetic science and mask sources.
    TestBase();

    /// Destroy synthetic sources before the base schedules QObject cleanup.
    ~TestBase();

    /// Return a synthetic source for single-threaded fixture setup.
    TestImage &source( size_t index /**< [in] source slot */ );

    /// Get the adaptive fill for the current rendered frame.
    QColor adaptiveMaskColor( rtimv::maskColorMode mode /**< [in] requested palette statistic */ );

    /// Take a Qt snapshot of the current rendered image.
    QImage renderedImage() const;

    /// Get the mask bits for the current rendered image.
    QBitArray displayMask() const;

  protected:
    /// Ignore GUI image allocation work in the backend test.
    void mtxL_postSetImsize( const uniqueLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the backend test.
    void mtxL_postColormode( rtimv::colormode mode /**< [in] requested mode */,
                             const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the backend test.
    void mtxL_postRecolor( const uniqueLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the backend test.
    void mtxL_postRecolor( const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the backend test.
    void mtxL_postChangeImdata( const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the backend test.
    void post_zoomLevel() override;
};

TestBase::TestBase()
{
    m_images.resize( 4, nullptr );
    m_images[0] = new TestImage( &m_rawMutex );
    m_images[2] = new TestImage( &m_rawMutex );
    m_images[1] = new TestImage( &m_rawMutex );
    source( 1 ).m_pixels = { 1, 1, 1, 1 };
    source( 2 ).m_pixels = { 1, 0, 1, 0 };
    mtxUL_changeImdata();
}

TestBase::~TestBase()
{
    for( auto &image : m_images )
    {
        delete image;
        image = nullptr;
    }
}

TestImage &TestBase::source( size_t index )
{
    return *static_cast<TestImage *>( m_images.at( index ) );
}

QColor TestBase::adaptiveMaskColor( rtimv::maskColorMode mode )
{
    sharedLockT lock( m_calMutex );
    return mtxL_calculateAdaptiveMaskColor( mode );
}

QImage TestBase::renderedImage() const
{
    return *m_qim;
}

QBitArray TestBase::displayMask() const
{
    return m_displayMask;
}

void TestBase::mtxL_postSetImsize( const uniqueLockT &lock )
{
    static_cast<void>( lock );
}

void TestBase::mtxL_postColormode( rtimv::colormode mode, const sharedLockT &lock )
{
    static_cast<void>( mode );
    static_cast<void>( lock );
}

void TestBase::mtxL_postRecolor( const uniqueLockT &lock )
{
    static_cast<void>( lock );
}

void TestBase::mtxL_postRecolor( const sharedLockT &lock )
{
    static_cast<void>( lock );
}

void TestBase::mtxL_postChangeImdata( const sharedLockT &lock )
{
    static_cast<void>( lock );
}

void TestBase::post_zoomLevel()
{
}

/// Check the known two-pixel sample without including excluded pixels as zeros.
void checkPair( const rtimv::globalStatsState &stats /**< [in] measured result */ )
{
    require( stats.m_enabled && stats.m_status == rtimv::globalStatsStatus::valid, "missing valid result" );
    require( stats.m_count == 2 && stats.m_min == 1 && stats.m_max == 3 && stats.m_mean == 2 && stats.m_median == 2,
             "incorrect selected-pixel statistics" );
}

/// Verify whole-image sampling and mask selection are independent of applying the mask.
void testGlobalSelection()
{
    TestBase base;
    require( base.colorBox_i0() == 0 && base.colorBox_i1() == 0 && base.colorBox_j0() == 0 && base.colorBox_j1() == 0 &&
                 base.colorBox_min() == 0 && base.colorBox_max() == 0,
             "initial image state had unset color-box values" );
    require( !base.globalStatsRequested() && base.globalStatsUseMaskRequested(), "incorrect default modes" );
    base.mtxUL_globalStats( true, false );
    auto stats = base.globalStats();
    require( stats.m_count == 4 && stats.m_min == 1 && stats.m_max == 200 && stats.m_mean == 76 &&
                 stats.m_median == 51.5f,
             "incorrect whole-image statistics" );
    base.applyMask( true );
    stats = base.globalStats();
    require( stats.m_count == 4 && stats.m_min == 0 && stats.m_max == 3 && stats.m_mean == 1 && stats.m_median == 0.5f,
             "whole-image statistics omitted processed zeros" );
    base.mtxUL_globalStats( true, true );
    checkPair( base.globalStats() );
    base.applyMask( false );
    checkPair( base.globalStats() );

    base.source( 2 ).detach();
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::noMask && base.globalStatsUseMaskRequested(),
             "mask loss lost the requested selection policy" );
    base.mtxUL_globalStats( true, false );
    require( base.globalStats().m_status == rtimv::globalStatsStatus::valid && base.globalStats().m_count == 4 &&
                 base.globalStats().m_mean == 76,
             "whole-image statistics required a mask" );
    base.source( 2 ).m_valid = true;
    base.source( 2 ).m_width = 1;
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::valid,
             "mask mismatch invalidated unrestricted statistics" );
    base.mtxUL_globalStats( true, true );
    require( base.globalStats().m_status == rtimv::globalStatsStatus::sizeMismatch, "mask mismatch was accepted" );
    base.mtxUL_globalStats( false, true );
    require( !base.globalStatsRequested() && base.globalStatsUseMaskRequested(), "disable lost mask preference" );
    base.mtxUL_globalStats( true, false );

    const float nan = std::numeric_limits<float>::quiet_NaN();
    base.source( 0 ).m_pixels = { 0, -4, nan, std::numeric_limits<float>::infinity() };
    base.mtxUL_changeImdata();
    stats = base.globalStats();
    require( stats.m_count == 2 && stats.m_min == -4 && stats.m_max == 0 && stats.m_mean == -2 && stats.m_median == -2,
             "unrestricted finite-value selection failed" );
    base.source( 0 ).m_pixels = { nan, nan, nan, nan };
    base.mtxUL_changeImdata();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::empty && base.globalStats().m_count == 0,
             "all non-finite global image retained results" );
    base.source( 0 ).m_width = base.source( 0 ).m_height = 1;
    base.source( 0 ).m_pixels = { 7 };
    base.mtxUL_changeImdata();
    require( base.globalStats().m_count == 1 && base.globalStats().m_median == 7, "single-pixel global image failed" );
}

/// Verify either correction survives loss or resizing of the other source on a static science frame.
void testCalibrationFallback()
{
    TestBase base;
    base.subtractDark( true );
    base.applyMask( true );
    require( base.calPixel( 0, 0 ) == 0 && base.calPixel( 1, 1 ) == 0,
             "dark subtraction and masking were not applied together" );

    base.source( 1 ).detach();
    base.updateImages();
    require( base.calPixel( 0, 0 ) == 1 && base.calPixel( 1, 1 ) == 0,
             "a detached dark image disabled an available mask" );
    base.source( 1 ).m_valid = true;
    base.source( 1 ).m_width = 1;
    base.updateImages();
    require( base.calPixel( 0, 0 ) == 1 && base.calPixel( 1, 1 ) == 0,
             "a mismatched dark image disabled an available mask" );

    base.source( 1 ).m_width = 2;
    base.source( 2 ).detach();
    base.updateImages();
    require( base.calPixel( 0, 0 ) == 0 && base.calPixel( 1, 1 ) == 199,
             "a detached mask disabled an available dark image" );
    base.source( 2 ).m_valid = true;
    base.source( 2 ).m_height = 1;
    base.updateImages();
    require( base.calPixel( 0, 0 ) == 0 && base.calPixel( 1, 1 ) == 199,
             "a mismatched mask disabled an available dark image" );

    base.source( 2 ).m_height = 2;
    base.updateImages();
    require( base.calPixel( 1, 1 ) == 0, "mask recovery did not recalibrate the current image" );
}

/// Verify masked selection, independent controls, and source lifecycle.
void testSelection()
{
    TestBase base;
    require( !base.globalStats().m_enabled, "global stats should default off" );
    base.mtxUL_globalStats( true, true );
    checkPair( base.globalStats() );
    base.subtractDark( true );
    require( base.globalStats().m_min == 0 && base.globalStats().m_mean == 1, "dark subtraction was not honored" );
    base.subtractDark( false );
    base.applyMask( true );
    checkPair( base.globalStats() );
    base.statsBox( true );
    base.statsBox( false );
    checkPair( base.globalStats() );
    base.applyMask( false );

    base.source( 2 ).m_pixels = { 0, 1, 0, 1 };
    base.source( 2 ).m_update = RTIMVIMAGE_IMUPDATE;
    base.updateImages();
    auto stats = base.globalStats();
    require( stats.m_count == 2 && stats.m_min == 100 && stats.m_max == 200 && stats.m_mean == 150,
             "mask-only update did not refresh selection" );

    base.source( 2 ).detach();
    base.updateImages();
    stats = base.globalStats();
    require( stats.m_enabled && stats.m_status == rtimv::globalStatsStatus::noMask && stats.m_count == 0,
             "mask loss retained stale results" );
    base.source( 2 ).m_valid = true;
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::valid, "mask recovery without a frame failed" );
    base.source( 2 ).m_width = 1;
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::sizeMismatch, "mask mismatch was accepted" );
    base.source( 2 ).m_width = 2;
    base.updateImages();

    base.source( 0 ).detach();
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::noImage && base.globalStats().m_count == 0,
             "science image loss retained stale results" );
    base.source( 0 ).m_valid = true;
    base.updateImages();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::valid, "science image recovery failed" );

    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    base.source( 0 ).m_pixels = { 0, -4, nan, inf };
    base.source( 2 ).m_pixels = { 1, 1, 1, 1 };
    base.mtxUL_changeImdata();
    stats = base.globalStats();
    require( stats.m_count == 2 && stats.m_min == -4 && stats.m_max == 0 && stats.m_mean == -2 && stats.m_median == -2,
             "zero, negative, or non-finite sample handling failed" );
    base.source( 2 ).m_pixels = { 0, 0, 1, 1 };
    base.mtxUL_changeImdata();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::empty,
             "all non-finite selection should be empty" );
    base.source( 2 ).m_pixels = { 0, 0.5f, nan, inf };
    base.mtxUL_changeImdata();
    require( base.globalStats().m_status == rtimv::globalStatsStatus::empty, "nonbinary mask values were included" );

    base.source( 0 ).m_width = base.source( 2 ).m_width = 1;
    base.source( 0 ).m_height = base.source( 2 ).m_height = 1;
    base.source( 0 ).m_pixels = { 7 };
    base.source( 2 ).m_pixels = { 1 };
    base.mtxUL_changeImdata();
    stats = base.globalStats();
    require( stats.m_count == 1 && stats.m_min == 7 && stats.m_max == 7 && stats.m_median == 7,
             "single-pixel image failed" );
    base.source( 0 ).m_width = base.source( 2 ).m_width = 2;
    base.source( 0 ).m_height = base.source( 2 ).m_height = 3;
    base.source( 0 ).m_pixels = { 1, 2, 3, 4, 5, 6 };
    base.source( 2 ).m_pixels = { 1, 1, 1, 1, 1, 1 };
    base.mtxUL_changeImdata();
    stats = base.globalStats();
    require( stats.m_count == 6 && stats.m_mean == 3.5f && stats.m_median == 3.5f && stats.m_max == 6,
             "nonsquare image or even median failed" );
    base.mtxUL_globalStats( false, true );
    base.mtxUL_changeImdata();
    require( !base.globalStats().m_enabled && base.globalStats().m_count == 0, "disable retained results" );
}

/// Check that mask reduction samples the actual processed buffer, including its final row and column.
void checkProcessedSelection( TestBase &base,     /**< [in] backend with a 3x3 image */
                              bool useMask = true /**< [in] whether to check the three mask-selected pixels */
)
{
    std::vector<float> selected{ base.calPixel( 0, 0 ), base.calPixel( 1, 2 ), base.calPixel( 2, 2 ) };
    if( !useMask )
    {
        selected.clear();
        for( uint32_t y = 0; y < 3; ++y )
            for( uint32_t x = 0; x < 3; ++x )
                selected.push_back( base.calPixel( x, y ) );
    }
    std::sort( selected.begin(), selected.end() );
    const auto stats = base.globalStats();
    double mean = 0;
    for( float value : selected )
        mean += value;
    mean /= selected.size();
    require( stats.m_count == selected.size() && stats.m_min == selected.front() && stats.m_max == selected.back() &&
                 stats.m_median == selected[selected.size() / 2] &&
                 std::fabs( stats.m_mean - mean ) < 1e-5 * std::max( 1.0, std::fabs( mean ) ),
             "global statistics did not use selected processed pixels" );
}

/// Exercise HP/LP and MTF without creating an alternate processing path.
void testProcessing()
{
    TestBase base;
    base.source( 0 ).m_width = base.source( 2 ).m_width = 3;
    base.source( 0 ).m_height = base.source( 2 ).m_height = 3;
    base.source( 0 ).m_pixels = { 1, 100, 2, 200, 3, 300, 4, 400, 5 };
    base.source( 2 ).m_pixels = { 1, 0, 0, 0, 0, 0, 0, 1, 1 };
    base.mtxUL_globalStats( true, true );
    base.lpFilter( rtimv::lpFilter::mean );
    base.lpfFW( 3 );
    base.applyLPFilter( true );
    checkProcessedSelection( base );
    base.mtxUL_globalStats( true, false );
    checkProcessedSelection( base, false );
    base.mtxUL_globalStats( true, true );
    base.applyMask( true );
    checkProcessedSelection( base );
    require( base.calPixel( 1, 1 ) != 0, "fixture did not filter a nonzero value into an excluded location" );
    base.hpFilter( rtimv::hpFilter::mean );
    base.hpfFW( 3 );
    base.applyHPFilter( true );
    checkProcessedSelection( base );
    base.mtxUL_globalStats( true, false );
    checkProcessedSelection( base, false );
    base.mtxUL_globalStats( true, true );
    base.applyMTF( true );
    checkProcessedSelection( base );
    base.mtxUL_globalStats( true, false );
    checkProcessedSelection( base, false );
    base.mtxUL_globalStats( true, true );
    base.applyMask( false );
    checkProcessedSelection( base );
}

/// Exercise sampling, sparse-aperture fallback, and an empty selection above the exact-scan limit.
void testAdaptiveMaskSampling()
{
    TestBase base;
    auto &image = base.source( 0 );
    auto &mask = base.source( 2 );
    image.m_width = mask.m_width = 259;
    image.m_height = mask.m_height = 257;
    image.m_pixels.assign( image.m_width * image.m_height, 64.0f );
    mask.m_pixels.assign( image.m_pixels.size(), 1.0f );
    image.m_pixels[0] = 0.0f;
    image.m_pixels[1] = 255.0f;
    mask.m_pixels.back() = 0.0f;
    base.applyMask( true );
    base.mtxUL_load_colorbar( rtimv::colorbar::grey, true );
    require( base.adaptiveMaskColor( rtimv::maskColorMode::median ) == QColor( 63, 63, 63 ),
             "sampled mask color did not resolve the dominant palette color" );

    std::fill( mask.m_pixels.begin(), mask.m_pixels.end(), 0.0f );
    mask.m_pixels[1] = 1.0f;
    base.mtxUL_changeImdata();
    require( base.adaptiveMaskColor( rtimv::maskColorMode::median ) == QColor( 255, 255, 255 ),
             "sparse mask color did not fall back to an exact scan" );

    mask.m_pixels[1] = 0.0f;
    base.mtxUL_changeImdata();
    require( !base.adaptiveMaskColor( rtimv::maskColorMode::median ).isValid(),
             "an entirely masked frame produced an adaptive color" );
}

/// Compare every index of a two-row indexed image, in display order.
void checkRecolorPixels( const QImage &image,                /**< [in] Rendered image. */
                         const std::array<int, 10> &expected /**< [in] Expected top-down palette indices. */
)
{
    require( image.format() == QImage::Format_Indexed8 && image.width() == 5 && image.height() == 2 &&
                 image.bytesPerLine() > image.width(),
             "recolor fixture did not produce a padded indexed image" );
    for( int y = 0; y < image.height(); ++y )
    {
        for( int x = 0; x < image.width(); ++x )
        {
            require( image.pixelIndex( x, y ) == expected[y * image.width() + x], "wrong recolored pixel index" );
        }
    }
}

/// Verify padded rows, flat and stretched indices, saturation, and Qt's copy-on-write behavior.
void testRecolorPixels()
{
    TestBase base;
    auto &image = base.source( 0 );
    auto &mask = base.source( 2 );
    image.m_width = mask.m_width = 5;
    image.m_height = mask.m_height = 2;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    image.m_pixels = { 10, 20, nan, 50, 1e31f, 0, 90, -inf, 40, 100 };
    mask.m_pixels = { 1, 1, 1, 1, 0, 1, 0, 1, 1, 1 };
    base.applyMask( true );
    base.mtxUL_load_colorbar( rtimv::colorbar::grey, false );
    base.stretch( rtimv::stretch::linear );
    base.minScaleData( 0 );
    base.maxScaleData( 100 );
    base.mtxUL_recolor();

    const auto linear = base.renderedImage();
    const std::array<int, 10> linearIndices{ 0, 0, 254, 101, 253, 25, 51, 254, 127, 0 };
    checkRecolorPixels( linear, linearIndices );
    QBitArray expectedMask( 10 );
    expectedMask.setBit( 1 );
    expectedMask.setBit( 9 );
    require( base.displayMask() == expectedMask, "ordinary mask bits were not in display order" );

    base.applySatMask( true );
    checkRecolorPixels( base.renderedImage(), { 0, 0, 254, 101, 253, 25, 51, 254, 127, 255 } );
    expectedMask.clearBit( 9 );
    require( base.displayMask() == expectedMask, "saturation did not take precedence over the ordinary mask" );

    base.maxScaleData( 0 );
    base.mtxUL_recolor();
    const auto flat = base.renderedImage();
    checkRecolorPixels( flat, { 0, 0, 254, 0, 0, 0, 0, 254, 0, 255 } );
    require( flat.colorTable() == linear.colorTable(), "recolor changed the palette" );
    checkRecolorPixels( linear, linearIndices );
}

} // namespace

/// Run backend regression checks.
int main( int argc /**< [in] argument count */, char **argv /**< [in] arguments */ )
{
    QCoreApplication app( argc, argv );
    try
    {
        testGlobalSelection();
        testCalibrationFallback();
        testSelection();
        testProcessing();
        testAdaptiveMaskSampling();
        testRecolorPixels();
    }
    catch( const std::exception &error )
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
