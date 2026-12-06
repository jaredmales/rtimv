/** \file rtimvServerJpeg_test.cpp
 * \brief Verify server JPEG scheduling, snapshot consistency, and request lifetime.
 */

#include "rtimvJpegEncoder.hpp"
#include "rtimvServerThread.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>

#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>

namespace
{

/// Fail with a diagnostic independently of NDEBUG.
void require( bool condition,     /**< [in] Required test condition. */
              const char *message /**< [in] Failure diagnostic. */
)
{
    if( !condition )
    {
        throw std::runtime_error( message );
    }
}

/// Exercise the production session and encoder with deterministic indexed frames and image credits.
class TestSession : public rtimvServerThread
{
  public:
    /// Create a session on the Qt owner thread without opening a transport connection.
    explicit TestSession( rtimvJpegEncoder &encoder /**< [in] Shared test encoder. */ );

    /// Set up the image and a single mask bit through the session's image buffer.
    void frame( int width,  /**< [in] Frame width. */
                int index,  /**< [in] Uniform grayscale palette index. */
                int maskBit /**< [in] Display-mask location. */
    );

    /// Enqueue a request and let the owner attempt admission without processing worker completions.
    std::shared_ptr<pendingImageRequest> request( remote_rtimv::Image &reply, /**< [out] Reply storage. */
                                                  double age = 0              /**< [in] Request age in seconds. */
    );
};

TestSession::TestSession( rtimvJpegEncoder &encoder ) : rtimvServerThread( "test", {}, 50, "test", false, encoder )
{
    m_connected = true;
}

void TestSession::frame( int width, int index, int maskBit )
{
    uniqueLockT lock( m_calMutex );
    mtxL_setImsize( width, 3, 1, lock );
    mtxL_load_colorbar( rtimv::colorbar::grey, false, lock );
    m_qim->fill( index );
    m_displayMask.fill( false, width * 3 );
    m_displayMask.setBit( maskBit );
    markResponseDirty();
}

std::shared_ptr<TestSession::pendingImageRequest> TestSession::request( remote_rtimv::Image &reply, double age )
{
    auto credit = std::make_shared<pendingImageRequest>();
    credit->m_reply = &reply;
    credit->m_includeDisplayMask = true;
    credit->m_maskColorMode = rtimv::maskColorMode::mean;
    credit->m_enqueueTime = mx::sys::get_curr_time() - age;
    enqueueImageRequest( credit );
    servicePendingImageRequests();
    return credit;
}

/// Confirm the decoded JPEG and metadata describe the same captured frame.
void checkFrame( const remote_rtimv::Image &reply, /**< [in] Completed image reply. */
                 int width,                        /**< [in] Captured frame width. */
                 int grey,                         /**< [in] Expected 8-bit grayscale pixel value. */
                 int quality,                      /**< [in] Captured JPEG quality. */
                 int maskBit                       /**< [in] Expected display-mask location. */
)
{
    require( reply.status() == remote_rtimv::IMAGE_STATUS_VALID && reply.nx() == width && reply.ny() == 3 &&
                 reply.quality() == quality && reply.response_serial() > 0 && reply.state_revision() > 0,
             "JPEG reply lost its captured frame metadata" );
    const QImage jpeg =
        QImage::fromData( reinterpret_cast<const uchar *>( reply.image().data() ), reply.image().size(), "jpeg" );
    require( jpeg.width() == width && jpeg.height() == 3 && jpeg.pixelColor( 0, 0 ) == QColor( grey, grey, grey ),
             "JPEG pixels did not match their snapshot metadata" );
    QBitArray expected( width * 3 );
    expected.setBit( maskBit );
    require( reply.display_mask() == std::string( expected.bits(), ( width * 3 + 7 ) / 8 ),
             "JPEG reply included the wrong display mask" );
}

/// Check concurrency across sessions, coalescing, active timeouts, and waiting cancellation.
void testConcurrentReplies()
{
    remote_rtimv::Image first, next, expired, cancelled, waiting;
    std::optional<TestSession> a, b, c;
    rtimvJpegEncoder encoder;
    encoder.setWorkerCount( 2 );
    a.emplace( encoder ).frame( 17, 0, 1 );
    b.emplace( encoder ).frame( 19, 0, 2 );
    c.emplace( encoder ).frame( 21, 0, 3 );

    auto firstCredit = a->request( first );
    auto expiredCredit = b->request( expired, 2 );
    auto cancelledCredit = c->request( cancelled );
    require( a->rpcActive() == 1 && b->rpcActive() == 1 && c->rpcActive() == 0 && c->pendingImageRequests() == 1,
             "two sessions should encode concurrently and the third should wait for capacity" );

    a->frame( 17, 253, 7 );
    a->quality( 85 );
    auto nextCredit = a->request( next );
    require( a->rpcActive() == 1 && a->pendingImageRequests() == 2, "one session started overlapping encodes" );

    b->prunePendingImageRequests( 1 );
    require( expiredCredit->m_finished && expired.status() == remote_rtimv::IMAGE_STATUS_TIMEOUT &&
                 expired.image().empty() && expired.state_revision() > 0 && b->rpcActive() == 1,
             "an encode in progress kept its expired request from timing out" );

    cancelledCredit->m_cancelled = true;
    c->servicePendingImageRequests();
    require( cancelledCredit->m_finished && cancelled.image().empty() && c->pendingImageRequests() == 0,
             "a waiting cancelled request was not removed" );
    c->frame( 23, 253, 6 );
    auto waitingCredit = c->request( waiting );

    QElapsedTimer timer;
    timer.start();
    while( ( !nextCredit->m_finished || !waitingCredit->m_finished || b->rpcActive() > 0 ) && timer.elapsed() < 5000 )
    {
        QCoreApplication::processEvents();
        QThread::msleep( 1 );
    }

    require( firstCredit->m_finished && nextCredit->m_finished && waitingCredit->m_finished && a->rpcActive() == 0 &&
                 b->rpcActive() == 0 && c->rpcActive() == 0,
             "encoder did not release all session references" );
    checkFrame( first, 17, 0, 50, 1 );
    checkFrame( next, 17, 255, 85, 7 );
    checkFrame( waiting, 23, 255, 50, 6 );
    require( first.response_serial() < next.response_serial() && first.state_revision() < next.state_revision(),
             "a new rendered frame lost its ordering after an older encode completed" );
    require( expired.image().empty() && expired.status() == remote_rtimv::IMAGE_STATUS_TIMEOUT,
             "a late encode modified an expired reply" );
}

/// Verify shutdown drains the job without processing its queued Qt completion.
void testShutdown()
{
    remote_rtimv::Image reply;
    std::optional<TestSession> session;
    auto encoder = std::make_unique<rtimvJpegEncoder>();
    encoder->setWorkerCount( 1 );
    session.emplace( *encoder ).frame( 17, 253, 0 );
    auto credit = session->request( reply );
    require( session->rpcActive() == 1, "shutdown fixture did not start an encode" );
    encoder.reset();
    require( credit->m_finished && session->rpcActive() == 0 && session->pendingImageRequests() == 0 &&
                 reply.image().empty(),
             "worker shutdown left a request or session reference active" );
    QCoreApplication::processEvents();
}

} // namespace

/// Run server JPEG tests on a real Qt event loop.
int main( int argc,   /**< [in] Argument count. */
          char **argv /**< [in] Qt command-line arguments. */
)
{
    QCoreApplication app( argc, argv );
    try
    {
        testConcurrentReplies();
        testShutdown();
    }
    catch( const std::exception &error )
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
