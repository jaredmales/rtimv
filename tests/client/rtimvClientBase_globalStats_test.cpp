/** \file rtimvClientBase_globalStats_test.cpp
 * \brief Test authoritative global-statistics state and asynchronous mode requests.
 */

#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

#include "rtimvClientBase.hpp"

namespace
{

/// Require a condition independently of NDEBUG.
void require( bool condition /**< [in] required condition */, const char *message /**< [in] failure description */ )
{
    if( !condition )
        throw std::runtime_error( message );
}

/// Process owner-checked Qt completion slots until a bounded condition is met.
template <typename Predicate>
bool waitUntil( Predicate condition /**< [in] completion condition */, int timeoutMs = 1500 /**< [in] wait bound */ )
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds( timeoutMs );
    while( !condition() && std::chrono::steady_clock::now() < deadline )
    {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 5 );
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    }
    return condition();
}

/// Client with normal image-state application and a real asynchronous setter transport.
class TestClient : public rtimvClientBase
{
  public:
    /// Connect directly to the local test service without unrelated image polling.
    explicit TestClient( int port /**< [in] local service port */ );

    /// Deliver a reply through the normal serial-ordered ImageReceived path.
    void deliver( remote_rtimv::Image reply /**< [in] image/state payload */ );

    /// Deliver two replies in the same Qt processing pass.
    void deliverPair( remote_rtimv::Image first, /**< [in] First completed reply. */
                      remote_rtimv::Image second /**< [in] Second completed reply. */
    );

    /// Feed a successful transport completion into the ImagePlease callback.
    void completeImageRequest( remote_rtimv::Image reply, /**< [in] Reply received by gRPC. */
                               uint64_t generation        /**< [in] Connection on which the request was sent. */
    );

    /// Check whether all queued scale writes have completed transport.
    bool scaleWritesIdle();

    /// Start a new connection generation while retaining user intent.
    void newGeneration();

    /// Simulate loss of the transport connection.
    void disconnectForTest();

    /// Check transport completion without processing its queued Qt slot.
    bool completionQueued();

  protected:
    /// Ignore GUI work in the transport test.
    void mtxL_postSetImsize( const uniqueLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the transport test.
    void mtxL_postColormode( rtimv::colormode mode /**< [in] requested mode */,
                             const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the transport test.
    void mtxL_postRecolor( const uniqueLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the transport test.
    void mtxL_postRecolor( const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the transport test.
    void mtxL_postChangeImdata( const sharedLockT &lock /**< [in] held lock */ ) override;

    /// Ignore GUI work in the transport test.
    void post_zoomLevel() override;
};

TestClient::TestClient( int port )
{
    m_foundation->m_connectionTimer.stop();
    QObject::disconnect( m_foundation, SIGNAL( ImageNeeded() ), m_foundation, SLOT( ImagePlease() ) );
    m_server = "127.0.0.1";
    m_port = port;
    setupConfig();
    config.nonOptions.push_back( "test-image" );
    loadConfig();
    m_connected = true;
}

void TestClient::deliver( remote_rtimv::Image reply )
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );
        m_completedImageReplies.push_back( std::move( reply ) );
    }
    ImageReceived();
}

void TestClient::deliverPair( remote_rtimv::Image first, remote_rtimv::Image second )
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );
        m_completedImageReplies.push_back( std::move( first ) );
    }
    deliver( std::move( second ) );
}

void TestClient::completeImageRequest( remote_rtimv::Image reply, uint64_t generation )
{
    auto state = std::make_shared<imageRequestState>();
    state->m_connectionGeneration = generation;
    state->m_reply = std::move( reply );
    uint64_t requestId;
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );
        requestId = m_nextImageRequestId++;
        m_inflightImageRequests.emplace( requestId, state );
    }
    ImagePlease_callback( requestId, std::move( state ), grpc::Status::OK );
}

bool TestClient::scaleWritesIdle()
{
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    return !m_setMinScalePending && !m_setMinScaleQueued && !m_setMaxScalePending && !m_setMaxScaleQueued;
}

void TestClient::newGeneration()
{
    { // mutex scope
        uniqueLockT lock( m_connectedMutex );
        ++m_connections;
    }
    finishConnection();
}

void TestClient::disconnectForTest()
{
    uniqueLockT lock( m_connectedMutex );
    m_connected = false;
}

bool TestClient::completionQueued()
{
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    return m_pendingGlobalStats && !m_globalStatsRpcPending;
}

void TestClient::mtxL_postSetImsize( const uniqueLockT &lock )
{
    static_cast<void>( lock );
}

void TestClient::mtxL_postColormode( rtimv::colormode mode, const sharedLockT &lock )
{
    static_cast<void>( mode );
    static_cast<void>( lock );
}

void TestClient::mtxL_postRecolor( const uniqueLockT &lock )
{
    static_cast<void>( lock );
}

void TestClient::mtxL_postRecolor( const sharedLockT &lock )
{
    static_cast<void>( lock );
}

void TestClient::mtxL_postChangeImdata( const sharedLockT &lock )
{
    static_cast<void>( lock );
}

void TestClient::post_zoomLevel()
{
}

/// Service that can delay setters and observe their ordering/cancellation.
class TestService : public remote_rtimv::rtimv::Service
{
  public:
    /// Whether setters should wait before applying the requested state.
    std::atomic<bool> m_hold{ false };

    /// Whether the setter should report an unsupported RPC.
    std::atomic<bool> m_unsupported{ false };

    /// Last applied mode on the server.
    std::atomic<bool> m_enabled{ false };

    /// Latest mask-selection policy received by the service.
    std::atomic<bool> m_useMask{ false };

    /// Count of received setters.
    std::atomic<int> m_calls{ 0 };

    /// Count of finished setters.
    std::atomic<int> m_finished{ 0 };

    /// Count of cancellations observed by the server.
    std::atomic<int> m_cancelled{ 0 };

    /// Whether a request was missing its deadline.
    std::atomic<bool> m_missingDeadline{ false };

    /// Hold scale writes so the client can coalesce requests during one RPC.
    std::atomic<bool> m_holdScale{ false };

    /// Total number of minimum and maximum scale RPCs received.
    std::atomic<int> m_scaleCalls{ 0 };

    /// Monotonic revision acknowledged on successful scale writes.
    std::atomic<uint64_t> m_scaleRevision{ 100 };

    /// Last minimum scale accepted by the fake server.
    std::atomic<float> m_minimum{ 0 };

    /// Last maximum scale accepted by the fake server.
    std::atomic<float> m_maximum{ 0 };

    /// Apply or withhold a mode request.
    grpc::Status SetGlobalStats( grpc::ServerContext *context /**< [in] request context */,
                                 const remote_rtimv::GlobalStatsRequest *request /**< [in] requested mode */,
                                 remote_rtimv::GlobalStatsResponse *reply /**< [out] empty response */
                                 ) override;

    /// Apply a minimum-scale write and report its revision.
    grpc::Status SetMinScale( grpc::ServerContext *context,              /**< [in] Request context. */
                              const remote_rtimv::ScaleRequest *request, /**< [in] Requested limit. */
                              remote_rtimv::ScaleResponse *reply         /**< [out] Acknowledging revision. */
                              ) override;

    /// Apply a maximum-scale write and report its revision.
    grpc::Status SetMaxScale( grpc::ServerContext *context,              /**< [in] Request context. */
                              const remote_rtimv::ScaleRequest *request, /**< [in] Requested limit. */
                              remote_rtimv::ScaleResponse *reply         /**< [out] Acknowledging revision. */
                              ) override;

  private:
    /// Apply or defer a scale change to the selected endpoint.
    grpc::Status writeScale( grpc::ServerContext *context,      /**< [in] Request context. */
                             float value,                       /**< [in] Requested limit. */
                             std::atomic<float> &endpoint,      /**< [out] Fake server's selected endpoint. */
                             remote_rtimv::ScaleResponse *reply /**< [out] Acknowledging revision. */
    );
};

grpc::Status TestService::SetGlobalStats( grpc::ServerContext *context,
                                          const remote_rtimv::GlobalStatsRequest *request,
                                          remote_rtimv::GlobalStatsResponse *reply )
{
    static_cast<void>( reply );
    ++m_calls;
    if( context->deadline() == std::chrono::system_clock::time_point::max() )
        m_missingDeadline = true;
    while( m_hold && !context->IsCancelled() )
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    if( context->IsCancelled() )
    {
        ++m_cancelled;
        return grpc::Status( grpc::StatusCode::CANCELLED, "cancelled" );
    }
    ++m_finished;
    if( m_unsupported.exchange( false ) )
        return grpc::Status( grpc::StatusCode::UNIMPLEMENTED, "old server" );
    m_enabled = request->enabled();
    m_useMask = request->use_mask();
    return grpc::Status::OK;
}

grpc::Status TestService::SetMinScale( grpc::ServerContext *context,
                                       const remote_rtimv::ScaleRequest *request,
                                       remote_rtimv::ScaleResponse *reply )
{
    return writeScale( context, request->value(), m_minimum, reply );
}

grpc::Status TestService::SetMaxScale( grpc::ServerContext *context,
                                       const remote_rtimv::ScaleRequest *request,
                                       remote_rtimv::ScaleResponse *reply )
{
    return writeScale( context, request->value(), m_maximum, reply );
}

grpc::Status TestService::writeScale( grpc::ServerContext *context,
                                      float value,
                                      std::atomic<float> &endpoint,
                                      remote_rtimv::ScaleResponse *reply )
{
    ++m_scaleCalls;
    while( m_holdScale && !context->IsCancelled() )
    {
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    }
    if( context->IsCancelled() )
    {
        return grpc::Status( grpc::StatusCode::CANCELLED, "cancelled" );
    }
    endpoint = value;
    reply->set_state_revision( ++m_scaleRevision );
    return grpc::Status::OK;
}

/// Build a metadata-only Image reply with deterministic selected-pixel statistics.
remote_rtimv::Image makeImage( uint64_t serial /**< [in] monotonic response serial */,
                               bool enabled,       /**< [in] authoritative mode */
                               bool useMask = true /**< [in] authoritative mask-selection policy */
)
{
    remote_rtimv::Image reply;
    reply.set_status( remote_rtimv::IMAGE_STATUS_VALID );
    reply.set_response_serial( serial );
    reply.set_nx( 2 );
    reply.set_ny( 2 );
    reply.set_nz( 1 );
    reply.set_image_timeout( 50 );
    auto *stats = reply.mutable_global_stats();
    stats->set_enabled( enabled );
    stats->set_use_mask( useMask );
    stats->set_status( enabled ? remote_rtimv::GLOBAL_STATS_VALID : remote_rtimv::GLOBAL_STATS_UNAVAILABLE );
    if( enabled )
    {
        stats->set_count( 2 );
        stats->set_min( 1 );
        stats->set_max( 3 );
        stats->set_mean( 2 );
        stats->set_median( 2 );
    }
    return reply;
}

/// Verify passive state updates, compatibility, and serial ordering without JPEG payloads.
void testState( int port /**< [in] service port */, TestService &service /**< [in] service observations */ )
{
    TestClient client( port );
    client.deliver( makeImage( 2, true ) );
    const auto stats = client.globalStats();
    require( stats.m_enabled && stats.m_count == 2 && stats.m_mean == 2 && stats.m_median == 2,
             "metadata-only Image did not apply global stats" );
    client.deliver( makeImage( 1, false ) );
    require( client.globalStats().m_enabled, "older Image overwrote global stats" );
    client.GlobalStatsUnavailable( 0 );
    require( client.globalStats().m_status == rtimv::globalStatsStatus::noImage && client.globalStats().m_count == 0,
             "image-unavailable reply retained measurements" );
    client.newGeneration();
    client.deliver( makeImage( 2, true ) );
    client.GlobalStatsUnavailable( 0 );
    require( client.globalStats().m_count == 2, "old connection invalidated a new result" );
    auto invalid = makeImage( 3, true );
    invalid.mutable_global_stats()->set_status( remote_rtimv::GLOBAL_STATS_NO_MASK );
    client.deliver( invalid );
    require( client.globalStats().m_status == rtimv::globalStatsStatus::noMask && client.globalStats().m_count == 0,
             "invalid reply retained measurement values" );
    auto oldServer = makeImage( 4, false );
    oldServer.clear_global_stats();
    client.deliver( oldServer );
    require( client.globalStats().m_status == rtimv::globalStatsStatus::unsupported, "old server was not detected" );
    client.mtxUL_globalStats( true, true );
    require( service.m_calls == 0, "unsupported server received mode RPC" );
    client.disconnectForTest();
    require( client.globalStats().m_count == 0 && client.globalStats().m_status == rtimv::globalStatsStatus::noImage,
             "disconnected client exposed measurements" );
}

/// Verify timeout metadata and JPEG frames can arrive in different orders.
void testIndependentMetadata( int port /**< [in] Service port. */ )
{
    TestClient client( port );
    auto frame = makeImage( 10, false );
    frame.set_state_revision( 20 );
    frame.set_nx( 3 );
    frame.set_ny( 2 );
    QImage pixels( 3, 2, QImage::Format_RGB32 );
    pixels.fill( Qt::red );
    QByteArray jpeg;
    QBuffer buffer( &jpeg );
    require( buffer.open( QIODevice::WriteOnly ) && pixels.save( &buffer, "jpeg" ), "could not encode test JPEG" );
    frame.set_image( jpeg.constData(), jpeg.size() );

    auto timeout = makeImage( 0, true );
    timeout.set_status( remote_rtimv::IMAGE_STATUS_TIMEOUT );
    timeout.set_state_revision( 21 );
    timeout.set_quality( 60 );
    client.deliverPair( std::move( frame ), timeout );
    require( client.nx() == 3 && client.ny() == 2, "newer timeout metadata suppressed the JPEG or resized it" );
    require( client.quality() == 60 && client.globalStats().m_count == 2,
             "newer timeout metadata did not update the displayed values" );

    timeout.set_state_revision( 22 );
    timeout.set_quality( 70 );
    client.completeImageRequest( timeout, 0 );
    require( client.quality() == 70 && client.nx() == 3 && client.ny() == 2,
             "ImagePlease callback discarded metadata from the current connection" );
    timeout.set_state_revision( 19 );
    timeout.set_quality( 40 );
    client.completeImageRequest( timeout, 0 );
    require( client.quality() == 70, "late timeout metadata overwrote a newer reply" );

    client.newGeneration();
    timeout.set_state_revision( 500 );
    client.completeImageRequest( timeout, 0 );
    require( client.quality() == 70, "timeout metadata from an old connection was applied" );
    timeout.set_state_revision( 1 );
    timeout.set_quality( 80 );
    client.completeImageRequest( timeout, 1 );
    require( client.quality() == 80, "metadata revision did not reset on reconnect" );
}

/// Verify scale writes coalesce and only confirmed snapshots update the cached limits.
void testScaleWrites( int port,            /**< [in] Service port. */
                      TestService &service /**< [in,out] Service observations and controls. */
)
{
    TestClient client( port );
    auto state = makeImage( 0, false );
    state.set_status( remote_rtimv::IMAGE_STATUS_TIMEOUT );
    state.set_state_revision( 1 );
    state.set_min_scale_data( 10 );
    state.set_max_scale_data( 100 );
    client.completeImageRequest( state, 0 );

    service.m_holdScale = true;
    client.minScaleData( 15 );
    require( waitUntil( [&]() { return service.m_scaleCalls == 1; } ), "minimum scale write did not reach the server" );
    client.minScaleData( 20 );
    client.minScaleData( 25 );
    client.maxScaleData( 90 );
    require( client.minScaleData() == 10 && client.maxScaleData() == 100,
             "client exposed a locally requested value before receiving server state" );
    service.m_holdScale = false;

    require( waitUntil( [&]() { return client.scaleWritesIdle(); } ) && service.m_scaleCalls == 3 &&
                 service.m_minimum == 25 && service.m_maximum == 90,
             "scale writes did not coalesce or stalled while waiting for a JPEG" );

    state.set_state_revision( 99 );
    state.set_quality( 80 );
    state.set_min_scale_data( 5 );
    state.set_max_scale_data( 110 );
    client.completeImageRequest( state, 0 );
    require( client.quality() == 80 && client.minScaleData() == 10 && client.maxScaleData() == 100,
             "metadata preceding the acknowledged writes overwrote the scale limits" );

    state.set_state_revision( service.m_scaleRevision.load() + 1 );
    state.set_min_scale_data( 25 );
    state.set_max_scale_data( 90 );
    client.completeImageRequest( state, 0 );
    require( client.minScaleData() == 25 && client.maxScaleData() == 90,
             "metadata following the acknowledged writes did not update both scale limits" );

    client.newGeneration();
    state.set_state_revision( 1 );
    state.set_min_scale_data( 0 );
    state.set_max_scale_data( 200 );
    client.completeImageRequest( state, 1 );
    require( client.minScaleData() == 0 && client.maxScaleData() == 200,
             "old scale acknowledgments blocked state from a new connection" );
}

/// Verify serialized last-intent-wins toggles and server-authoritative state.
void testRequests( int port /**< [in] service port */, TestService &service /**< [in,out] service controls */ )
{
    TestClient client( port );
    client.deliver( makeImage( 1, false ) );
    service.m_hold = true;
    client.mtxUL_globalStats( true, true );
    require( waitUntil( [&]() { return service.m_calls == 1; } ), "setter did not reach server" );
    require( !client.globalStats().m_enabled && client.globalStatsRequested() && client.globalStatsPending(),
             "local intent replaced authoritative cache" );
    client.mtxUL_globalStats( false, true );
    client.mtxUL_globalStats( true, true );
    client.mtxUL_globalStats( false, true );
    require( service.m_calls == 1, "concurrent setters were not coalesced" );
    service.m_hold = false;
    require( waitUntil( [&]() { return service.m_finished == 2 && !client.globalStatsPending(); } ),
             "latest mode was not dispatched after completion" );
    require( !service.m_enabled && service.m_calls == 2 && !service.m_missingDeadline, "wrong final mode or deadline" );

    client.mtxUL_globalStats( true, true );
    require( waitUntil( [&]() { return service.m_finished == 3; } ), "enable request was not sent" );
    require( !client.globalStats().m_enabled, "RPC acknowledgement overwrote Image cache" );
    client.deliver( makeImage( 2, true ) );
    require( waitUntil( [&]() { return !client.globalStatsPending(); } ), "Image did not confirm mode" );
    require( client.globalStats().m_count == 2, "Image statistics were lost" );

    client.newGeneration();
    require( client.globalStats().m_count == 0 && client.globalStatsRequested(),
             "reconnect did not clear results/preserve intent" );
    client.deliver( makeImage( 1, false ) );
    require( waitUntil( [&]() { return service.m_finished == 4; } ), "reconnect did not restore requested mode" );
    client.deliver( makeImage( 2, true ) );
    require( waitUntil( [&]() { return !client.globalStatsPending(); } ), "reconnect result did not settle" );
}

/// Verify mask-only toggles are coalesced, confirmed through Image, and restored after reconnect.
void testMaskPolicy( int port /**< [in] service port */, TestService &service /**< [in,out] service controls */ )
{
    TestClient client( port );
    client.deliver( makeImage( 1, true, true ) );
    const int calls = service.m_calls;
    service.m_hold = true;
    client.mtxUL_globalStats( true, false );
    require( waitUntil( [&]() { return service.m_calls == calls + 1; } ), "mask-only setter did not reach server" );
    require( client.globalStats().m_useMask && !client.globalStatsUseMaskRequested() && client.globalStatsPending(),
             "mask intent overwrote the authoritative result" );
    client.mtxUL_globalStats( true, true );
    client.mtxUL_globalStats( true, false );
    client.mtxUL_globalStats( true, true );
    require( service.m_calls == calls + 1, "mask-only requests ran concurrently" );
    service.m_hold = false;
    require( waitUntil( [&]() { return service.m_finished == calls + 2 && !client.globalStatsPending(); } ) &&
                 service.m_enabled && service.m_useMask,
             "latest mask-only intent was not dispatched" );
    client.mtxUL_globalStats( true, false );
    require( waitUntil( [&]() { return service.m_finished == calls + 3; } ) && client.globalStatsPending() &&
                 client.globalStats().m_useMask,
             "setter acknowledgement replaced authoritative mask selection" );
    client.deliver( makeImage( 2, true, false ) );
    require( waitUntil( [&]() { return !client.globalStatsPending(); } ) && !client.globalStats().m_useMask,
             "Image did not confirm mask selection" );
    client.newGeneration();
    client.deliver( makeImage( 1, false, true ) );
    require( waitUntil( [&]() { return service.m_finished == calls + 4; } ) && service.m_enabled && !service.m_useMask,
             "reconnect did not restore both global-statistics settings" );
    client.deliver( makeImage( 2, true, false ) );
    require( waitUntil( [&]() { return !client.globalStatsPending(); } ), "restored policy did not settle" );
}

/// Verify an unsupported RPC is remembered and stale failures cannot poison a new connection.
void testUnsupportedAndStale( int port /**< [in] service port */,
                              TestService &service /**< [in,out] service controls */ )
{
    {
        TestClient client( port );
        client.deliver( makeImage( 1, false ) );
        const int calls = service.m_calls;
        service.m_unsupported = true;
        client.mtxUL_globalStats( true, true );
        require( waitUntil( [&]() { return client.globalStats().m_status == rtimv::globalStatsStatus::unsupported; } ),
                 "unsupported RPC was not handled" );
        client.deliver( makeImage( 2, false ) );
        require( client.globalStats().m_status == rtimv::globalStatsStatus::unsupported && !client.globalStatsPending(),
                 "unsupported RPC caused a permanent pending state" );
        require( service.m_calls == calls + 1, "unsupported setter was retried" );
        client.mtxUL_globalStats( false, true );
        require( !client.globalStatsRequested(), "unsupported overlay could not be disabled" );
    }
    {
        TestClient client( port );
        client.deliver( makeImage( 1, false ) );
        service.m_hold = true;
        const int calls = service.m_calls;
        client.mtxUL_globalStats( true, true );
        require( waitUntil( [&]() { return service.m_calls > calls; } ), "old-generation request was not sent" );
        client.newGeneration();
        client.deliver( makeImage( 1, false ) );
        service.m_unsupported = true;
        service.m_hold = false;
        require( waitUntil( [&]() { return service.m_calls == calls + 2 && service.m_enabled; } ),
                 "old callback prevented the new-generation request" );
        client.deliver( makeImage( 2, true ) );
        require( waitUntil( [&]() { return !client.globalStatsPending(); } ) && client.connected() &&
                     client.globalStats().m_status == rtimv::globalStatsStatus::valid,
                 "stale callback damaged new-generation state" );
    }
}

/// Verify an expired setter clears measurements and preserves intent for reconnect.
void testDeadline( int port /**< [in] service port */, TestService &service /**< [in,out] service controls */ )
{
    TestClient client( port );
    client.deliver( makeImage( 1, false ) );
    service.m_hold = true;
    client.mtxUL_globalStats( true, true );
    require( waitUntil( [&]() { return !client.connected(); }, 3500 ), "setter deadline did not complete" );
    require( client.globalStatsRequested() && client.globalStats().m_count == 0,
             "deadline lost intent or retained results" );
    service.m_hold = false;
}

/// Verify shutdown cancels transport and does not require queued Qt completion processing.
void testShutdown( int port /**< [in] service port */, TestService &service /**< [in,out] service controls */ )
{
    service.m_hold = true;
    const int calls = service.m_calls;
    auto client = std::make_unique<TestClient>( port );
    client->deliver( makeImage( 1, false ) );
    client->mtxUL_globalStats( true, true );
    require( waitUntil( [&]() { return service.m_calls > calls; } ), "stalled request was not dispatched" );
    const auto start = std::chrono::steady_clock::now();
    client.reset();
    require( std::chrono::steady_clock::now() - start < std::chrono::milliseconds( 1500 ),
             "shutdown waited for deadline" );
    require( waitUntil( [&]() { return service.m_cancelled > 0; } ), "shutdown did not cancel transport" );
    service.m_hold = false;

    client = std::make_unique<TestClient>( port );
    client->deliver( makeImage( 1, false ) );
    client->mtxUL_globalStats( true, true );
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 2 );
    while( !client->completionQueued() && std::chrono::steady_clock::now() < deadline )
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    require( client->completionQueued(), "could not retain queued completion" );
    client.reset();
    QCoreApplication::processEvents();
}

} // namespace

/// Run transport regressions against a loopback gRPC service.
int main( int argc /**< [in] argument count */, char **argv /**< [in] arguments */ )
{
    QCoreApplication app( argc, argv );
    TestService service;
    int port = 0;
    grpc::ServerBuilder builder;
    builder.AddListeningPort( "127.0.0.1:0", grpc::InsecureServerCredentials(), &port );
    builder.RegisterService( &service );
    auto server = builder.BuildAndStart();
    try
    {
        require( server && port, "could not start test service" );
        testState( port, service );
        testIndependentMetadata( port );
        testScaleWrites( port, service );
        testRequests( port, service );
        testMaskPolicy( port, service );
        testUnsupportedAndStale( port, service );
        testDeadline( port, service );
        testShutdown( port, service );
    }
    catch( const std::exception &error )
    {
        service.m_hold = false;
        service.m_holdScale = false;
        if( server )
            server->Shutdown( std::chrono::system_clock::now() );
        std::cerr << error.what() << '\n';
        return 1;
    }
    server->Shutdown( std::chrono::system_clock::now() );
    return 0;
}
