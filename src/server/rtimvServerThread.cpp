/** \file rtimvServerThread.cpp
 * \brief Definitions for the rtimvServerThread class
 *
 *
 */

#include "rtimvServerThread.hpp"
#include "rtimvJpegEncoder.hpp"
#include "rtimvLog.hpp"
#include "rtimvColorGRPC.hpp"
#include "rtimvFilterGRPC.hpp"

#include <algorithm>

namespace
{
std::string image0OrUnknown( rtimvServerThread *imageTh )
{
    if( imageTh == nullptr )
    {
        return "unknown";
    }

    std::string im0 = imageTh->imageName( 0 );
    if( im0.empty() )
    {
        return "unknown";
    }

    return im0;
}

} // namespace

class rtimvServerThread::pendingImageReactor : public grpc::ServerUnaryReactor
{
  public:
    /// Keep the session active until gRPC completes the image request.
    pendingImageReactor( rtimvServerThread *imageTh,                  /**< [in] Session serving the request. */
                         std::shared_ptr<pendingImageRequest> request /**< [in] Request shared with the owner thread. */
                         )
        : m_imageTh( imageTh ), m_request( std::move( request ) )
    {
        if( m_imageTh )
        {
            m_imageTh->rpcBegin();
        }

        if( m_request )
        {
            m_request->m_reactor = this;
        }
    }

  private:
    /// Release the gRPC reference to the session and destroy the reactor.
    void OnDone() override
    {
        if( m_request )
        {
            m_request->m_done.store( true, std::memory_order_release );
        }

        if( m_imageTh )
        {
            m_imageTh->rpcEnd();
        }

        delete this;
    }

    /// Mark the request cancelled and wake the owner thread to prune it.
    void OnCancel() override
    {
        if( m_request )
        {
            m_request->m_cancelled.store( true, std::memory_order_release );
            if( m_imageTh )
            {
                m_imageTh->schedulePendingImageService();
            }
        }
    }

    rtimvServerThread *m_imageTh{ nullptr }; ///< Owning server thread used to track active reactor lifetimes.

    std::shared_ptr<pendingImageRequest> m_request; ///< Shared request state tracked across cancel/done reactions.
};

bool rtimvServerThread::pendingImageRequest::finish( const grpc::Status &status )
{
    if( m_finished.exchange( true, std::memory_order_acq_rel ) )
    {
        return false;
    }

    if( m_reactor == nullptr )
    {
        return false;
    }

    m_reactor->Finish( status );
    return true;
}

rtimvServerThread::rtimvServerThread( const std::string &uri,
                                      std::shared_ptr<std::vector<std::string>> argv,
                                      int defaultQuality,
                                      const std::string &calledName,
                                      bool includeAppName,
                                      rtimvJpegEncoder &jpegEncoder,
                                      QObject *parent )
    : QThread( parent ), m_uri( uri ), m_defaultQuality( defaultQuality ), m_calledName( calledName ),
      m_includeAppName( includeAppName ), m_jpegEncoder( jpegEncoder )
{
    m_configPathCLBase_env = "RTIMV_CONFIG_PATH"; // Tells mx::application to look for this env var.

    m_imageTimeout = 100;

    connect( this, SIGNAL( gotosleep() ), this, SLOT( sleep() ) );
    connect( this, SIGNAL( servicePending() ), this, SLOT( servicePendingImageRequests() ), Qt::QueuedConnection );
    connect( m_foundation,
             &rtimvBaseObject::globalStatsUpdated,
             this,
             &rtimvServerThread::markResponseDirty,
             Qt::DirectConnection );
    connect( m_foundation, &rtimvBaseObject::cubeDirUpdated, this, &rtimvServerThread::markResponseDirty );
    connect( m_foundation, &rtimvBaseObject::cubeFPSUpdated, this, &rtimvServerThread::markResponseDirty );

    lastRequest( -1 ); // set to now

    std::cout << rtimv::formatServerLogMessage(
                     m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "thread started" )
              << '\n';

    m_argv = argv;
}

rtimvServerThread::~rtimvServerThread()
{
}

void rtimvServerThread::setupConfig()
{
    rtimvBase::setupConfig();

    config.add( "quality",
                "",
                "quality",
                mx::app::argType::Required,
                "",
                "quality",
                false,
                "int",
                "JPEG transport quality for this image stream.  Range is 0 to 100." );
}

void rtimvServerThread::loadConfig()
{
    rtimvBase::loadConfig();

    m_startupQualitySet = config.isSet( "quality" );
    config( m_startupQuality, "quality" );
    m_startupQuality = std::clamp( m_startupQuality, 0, 100 );
}

void rtimvServerThread::configure()
{
    if( !m_argv )
    {
        std::cerr << rtimv::formatServerLogMessage( m_calledName,
                                                    m_includeAppName,
                                                    m_uri,
                                                    image0OrUnknown( this ),
                                                    "configure failed: missing argv" )
                  << '\n';
        m_configured.store( -1, std::memory_order_relaxed );
        return;
    }

    std::vector<const char *> argv( m_argv->size() + 1, NULL );
    for( size_t index = 0; index < m_argv->size(); ++index )
    {
        argv[index] = ( *m_argv )[index].c_str();
    }

    m_argv = nullptr;

    m_configured.store( 0, std::memory_order_relaxed );
    std::cout << rtimv::formatServerLogMessage(
                     m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "configuring" )
              << '\n';

    try
    {
        setup( argv.size() - 1, const_cast<char **>( argv.data() ) );
        quality( m_defaultQuality );
        if( m_startupQualitySet )
        {
            quality( m_startupQuality );
        }
        m_configured.store( 1, std::memory_order_relaxed );
        m_foundation->m_imageTimer.start( m_imageTimeout );
        std::cout << rtimv::formatServerLogMessage(
                         m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "configured" )
                  << '\n';
    }
    catch( ... )
    {
        std::cerr << rtimv::formatServerLogMessage(
                         m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "configure failed: exception" )
                  << '\n';
        m_configured.store( -1, std::memory_order_relaxed );
    }
}

int rtimvServerThread::configured()
{
    return m_configured.load( std::memory_order_relaxed );
}

void rtimvServerThread::onConnect()
{
    m_connected = true;
    m_asleep.store( false, std::memory_order_relaxed );
    std::cout << rtimv::formatServerLogMessage(
                     m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "image connected" )
              << '\n';
}

void rtimvServerThread::mtxL_postSetImsize( const uniqueLockT &lock )
{
    assert( lock.owns_lock() );
}

void rtimvServerThread::post_zoomLevel()
{
}

void rtimvServerThread::mtxUL_recolor()
{
    sharedLockT lock( m_calMutex );

    mtxL_recolor( lock );
}

void rtimvServerThread::mtxL_postRecolor( const uniqueLockT &lock )
{
    static_cast<void>( lock );

    markResponseDirty();
}

void rtimvServerThread::mtxL_postRecolor( const sharedLockT &lock )
{
    static_cast<void>( lock );

    markResponseDirty();
}

void rtimvServerThread::mtxL_postChangeImdata( const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    RTIMV_DEBUG_BREADCRUMB
}

void rtimvServerThread::mtxL_postColormode( rtimv::colormode m, const sharedLockT &lock )
{
    static_cast<void>( m );
    static_cast<void>( lock );
}

void rtimvServerThread::mtxL_copyDisplayMask( remote_rtimv::Image &reply,
                                              bool includeDisplayMask,
                                              rtimv::maskColorMode mode,
                                              const uniqueLockT &lock )
{
    assert( lock.owns_lock() );

    if( includeDisplayMask && !m_displayMask.isEmpty() )
    {
        reply.set_display_mask( m_displayMask.bits(), ( static_cast<size_t>( m_displayMask.size() ) + 7 ) / 8 );
        const QColor color = mtxL_calculateAdaptiveMaskColor( mode );
        if( color.isValid() )
        {
            reply.set_adaptive_mask_color( color.rgb() );
        }
    }
}

bool rtimvServerThread::readPixel( uint32_t x, uint32_t y, float &value )
{
    assert( QThread::currentThread() == thread() );
    sharedLockT lock( m_calMutex );
    if( !connected() || !m_calData || x >= m_nx || y >= m_ny )
    {
        return false;
    }

    value = calPixel( x, y );
    return true;
}

uint64_t rtimvServerThread::setScaleLimit( bool maximum, float limit )
{
    assert( QThread::currentThread() == thread() );
    if( limit == ( maximum ? maxScaleData() : minScaleData() ) )
    {
        return ++m_stateRevision;
    }
    if( maximum )
    {
        maxScaleData( limit );
    }
    else
    {
        minScaleData( limit );
    }
    mtxUL_recolor();
    return ++m_stateRevision;
}

int rtimvServerThread::quality()
{
    return m_quality.load( std::memory_order_relaxed );
}

void rtimvServerThread::quality( int q )
{
    if( q < 0 )
    {
        q = 0;
    }
    else if( q > 100 )
    {
        q = 100;
    }

    int oldQ = m_quality.exchange( q, std::memory_order_relaxed );

    if( oldQ != q )
    {
        markResponseDirty();
    }
}

double rtimvServerThread::lastRequest()
{
    return m_lastRequest.load( std::memory_order_relaxed );
}

void rtimvServerThread::lastRequest( double lr )
{
    if( lr < 0 )
    {
        lr = mx::sys::get_curr_time();
    }

    m_lastRequest.store( lr, std::memory_order_relaxed );
}

double rtimvServerThread::sinceLastRequest()
{
    double now = mx::sys::get_curr_time();

    return now - m_lastRequest.load( std::memory_order_relaxed );
}

bool rtimvServerThread::asleep()
{
    return m_asleep.load( std::memory_order_relaxed );
}

void rtimvServerThread::rpcBegin()
{
    m_activeRpc.fetch_add( 1, std::memory_order_relaxed );
}

void rtimvServerThread::rpcEnd()
{
    m_activeRpc.fetch_sub( 1, std::memory_order_acq_rel );
}

uint32_t rtimvServerThread::rpcActive()
{
    return m_activeRpc.load( std::memory_order_acquire );
}

grpc::ServerUnaryReactor *rtimvServerThread::newImagePleaseReactor( remote_rtimv::Image *reply,
                                                                    const remote_rtimv::ImageRequest &options )
{
    std::shared_ptr<pendingImageRequest> request = std::make_shared<pendingImageRequest>();
    request->m_reply = reply;
    request->m_includeDisplayMask = options.include_display_mask();
    request->m_maskColorMode = rtimv::grpc2maskColorMode( options.mask_color_mode() );
    request->m_enqueueTime = mx::sys::get_curr_time();

    auto *reactor = new pendingImageReactor( this, request );

    enqueueImageRequest( request );

    return reactor;
}

void rtimvServerThread::enqueueImageRequest( std::shared_ptr<pendingImageRequest> request )
{
    if( !request )
    {
        return;
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_pendingImageMutex );
        m_pendingImageRequests.push_back( std::move( request ) );
    }

    schedulePendingImageService();
}

void rtimvServerThread::prunePendingImageRequests( double timeoutSeconds )
{
    assert( QThread::currentThread() == thread() );

    std::deque<std::shared_ptr<pendingImageRequest>> cancelledRequests;
    std::deque<std::shared_ptr<pendingImageRequest>> timedOutRequests;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_pendingImageMutex );

        const double now = mx::sys::get_curr_time();
        auto requestIt = m_pendingImageRequests.begin();
        while( requestIt != m_pendingImageRequests.end() )
        {
            if( !( *requestIt ) )
            {
                requestIt = m_pendingImageRequests.erase( requestIt );
                continue;
            }

            if( ( *requestIt )->m_done.load( std::memory_order_acquire ) )
            {
                requestIt = m_pendingImageRequests.erase( requestIt );
                continue;
            }

            if( ( *requestIt )->m_cancelled.load( std::memory_order_acquire ) )
            {
                cancelledRequests.push_back( *requestIt );
                requestIt = m_pendingImageRequests.erase( requestIt );
                continue;
            }

            if( timeoutSeconds > 0 && now - ( *requestIt )->m_enqueueTime > timeoutSeconds )
            {
                timedOutRequests.push_back( *requestIt );
                requestIt = m_pendingImageRequests.erase( requestIt );
                continue;
            }

            ++requestIt;
        }
    }

    for( auto &request : cancelledRequests )
    {
        if( !request || request->m_done.load( std::memory_order_acquire ) )
        {
            continue;
        }

        request->finish( grpc::Status::OK );
    }

    for( auto &request : timedOutRequests )
    {
        if( !request || request->m_reply == nullptr || request->m_done.load( std::memory_order_acquire ) )
        {
            continue;
        }

        if( connected() )
        {
            request->m_reply->set_status( remote_rtimv::IMAGE_STATUS_TIMEOUT );
            populateImageReply( request->m_reply );
        }
        else
        {
            request->m_reply->set_status( remote_rtimv::IMAGE_STATUS_NO_IMAGE );
        }

        request->finish( grpc::Status::OK );
    }
}

size_t rtimvServerThread::pendingImageRequests()
{
    std::lock_guard<std::mutex> lock( m_pendingImageMutex );
    return m_pendingImageRequests.size();
}

void rtimvServerThread::servicePendingImageRequests()
{
    assert( QThread::currentThread() == thread() );
    m_servicePendingScheduled.store( false, std::memory_order_relaxed );
    serviceImageRequest( false );
}

void rtimvServerThread::serviceImageRequest( bool encoderAvailable )
{
    assert( QThread::currentThread() == thread() );
    if( encoderAvailable )
    {
        m_waitingForEncoder = false;
    }
    prunePendingImageRequests( 0 );
    if( m_encodingRequest || pendingImageRequests() == 0 )
    {
        return;
    }

    if( asleep() )
    {
        wakeup();
    }

    const bool hasImage = connected() && m_qim && !m_qim->isNull();
    if( hasImage && m_responseSerial.load( std::memory_order_relaxed ) == m_lastDeliveredSerial )
    {
        return;
    }
    if( hasImage && !encoderAvailable )
    {
        if( !m_waitingForEncoder )
        {
            m_waitingForEncoder = true;
            m_jpegEncoder.enqueue( this );
        }
        return;
    }

    std::shared_ptr<pendingImageRequest> request;
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_pendingImageMutex );

        if( !m_pendingImageRequests.empty() )
        {
            request = m_pendingImageRequests.front();
            if( !hasImage )
            {
                m_pendingImageRequests.pop_front();
            }
        }
    }

    if( !request )
    {
        return;
    }

    if( request->m_done.load( std::memory_order_acquire ) )
    {
        schedulePendingImageService();
        return;
    }

    if( request->m_cancelled.load( std::memory_order_acquire ) )
    {
        if( !hasImage )
        {
            request->finish( grpc::Status::OK );
        }
        schedulePendingImageService();
        return;
    }

    if( !hasImage )
    {
        if( request->m_reply )
        {
            request->m_reply->set_status( remote_rtimv::IMAGE_STATUS_NO_IMAGE );
        }
        request->finish( grpc::Status::OK );
        if( pendingImageRequests() > 0 )
        {
            schedulePendingImageService();
        }
        return;
    }

    QImage snapshot;
    { // mutex scope
        uniqueLockT lock( m_calMutex );
        snapshot = *m_qim;
        m_encodingReply.set_status( remote_rtimv::IMAGE_STATUS_VALID );
        m_encodingReply.set_response_serial( m_responseSerial.load( std::memory_order_relaxed ) );
        populateImageReply( &m_encodingReply );
        mtxL_copyDisplayMask( m_encodingReply, request->m_includeDisplayMask, request->m_maskColorMode, lock );
    }
    m_encodingRequest = std::move( request );
    m_jpegEncoder.encode( this, std::move( snapshot ), m_encodingReply.quality() );
}

void rtimvServerThread::finishImageEncode( std::string jpeg, bool stopping )
{
    assert( QThread::currentThread() == thread() );
    assert( m_encodingRequest );
    auto request = std::move( m_encodingRequest );
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_pendingImageMutex );
        if( !m_pendingImageRequests.empty() && m_pendingImageRequests.front() == request )
        {
            m_pendingImageRequests.pop_front();
        }
    }

    if( !request->m_finished.load( std::memory_order_acquire ) && !request->m_done.load( std::memory_order_acquire ) )
    {
        if( !stopping && !request->m_cancelled.load( std::memory_order_acquire ) && request->m_reply )
        {
            if( jpeg.empty() )
            {
                request->m_reply->set_status( remote_rtimv::IMAGE_STATUS_NO_IMAGE );
            }
            else
            {
                m_lastDeliveredSerial = m_encodingReply.response_serial();
                lastRequest( -1 );
                m_encodingReply.set_image( std::move( jpeg ) );
                request->m_reply->Swap( &m_encodingReply );
            }
        }
        request->finish( stopping ? grpc::Status( grpc::UNAVAILABLE, "JPEG encoder is stopping" ) : grpc::Status::OK );
    }

    m_encodingReply.Clear();
    if( !stopping && pendingImageRequests() > 0 )
    {
        schedulePendingImageService();
    }
}

void rtimvServerThread::markResponseDirty()
{
    m_responseSerial.fetch_add( 1, std::memory_order_relaxed );
    schedulePendingImageService();
}

void rtimvServerThread::populateImageReply( remote_rtimv::Image *reply )
{
    if( reply == nullptr )
    {
        return;
    }

    const auto state = imageState();
    reply->set_state_revision( ++m_stateRevision );
    for( const auto &source : state.m_sources )
    {
        auto *sourceReply = reply->add_image_sources();
        sourceReply->set_key( source.m_key );
        sourceReply->set_fits_path( source.m_fitsPath );
    }

    reply->set_nx( nx() );
    reply->set_ny( ny() );
    reply->set_nz( state.m_cube.m_planeCount );
    reply->set_no( state.m_cube.m_plane );

    reply->set_atime( imageTime() );
    reply->set_fps( fpsEst() );

    reply->set_saturated( saturated() );

    reply->set_min_image_data( minImageData() );
    reply->set_max_image_data( maxImageData() );
    reply->set_min_scale_data( minScaleData() );
    reply->set_max_scale_data( maxScaleData() );
    reply->set_source_bytes_per_pixel( bytesPerPixel( 0 ) );

    reply->set_colorbar( rtimv::colorbar2grpc( colorbar() ) );
    reply->set_colormode( rtimv::colormode2grpc( colormode() ) );
    reply->set_colorstretch( rtimv::stretch2grpc( stretch() ) );

    reply->set_autoscale( autoScale() );

    reply->set_subtract_dark( subtractDark() );
    reply->set_apply_mask( applyMask() );
    reply->set_apply_sat_mask( applySatMask() );

    reply->set_image_timeout( imageTimeout() );
    reply->set_cube_dir( state.m_cube.m_direction );
    reply->set_cube_playback_fps( state.m_cube.m_playbackFPS );
    reply->set_quality( quality() );

    reply->set_hp_filter( rtimv::hpFilter2grpc( hpFilter() ) );
    reply->set_hpf_fw( hpfFW() );
    reply->set_apply_hp_filter( applyHPFilter() );

    reply->set_lp_filter( rtimv::lpFilter2grpc( lpFilter() ) );
    reply->set_lpf_fw( lpfFW() );
    reply->set_apply_lp_filter( applyLPFilter() );

    reply->set_apply_mtf( applyMTF() );

    reply->set_stats_box( statsBox() );
    reply->set_stats_box_i0( statsBox_i0() );
    reply->set_stats_box_i1( statsBox_i1() );
    reply->set_stats_box_j0( statsBox_j0() );
    reply->set_stats_box_j1( statsBox_j1() );
    reply->set_stats_box_min( statsBox_min() );
    reply->set_stats_box_max( statsBox_max() );
    reply->set_stats_box_mean( statsBox_mean() );
    reply->set_stats_box_median( statsBox_median() );

    const auto stats = globalStats();
    auto *statsReply = reply->mutable_global_stats();
    statsReply->set_enabled( stats.m_enabled );
    statsReply->set_use_mask( stats.m_useMask );
    switch( stats.m_status )
    {
    case rtimv::globalStatsStatus::valid:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_VALID );
        break;
    case rtimv::globalStatsStatus::noImage:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_NO_IMAGE );
        break;
    case rtimv::globalStatsStatus::noMask:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_NO_MASK );
        break;
    case rtimv::globalStatsStatus::sizeMismatch:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_SIZE_MISMATCH );
        break;
    case rtimv::globalStatsStatus::empty:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_EMPTY );
        break;
    default:
        statsReply->set_status( remote_rtimv::GLOBAL_STATS_UNAVAILABLE );
        break;
    }
    statsReply->set_count( stats.m_count );
    statsReply->set_min( stats.m_min );
    statsReply->set_max( stats.m_max );
    statsReply->set_mean( stats.m_mean );
    statsReply->set_median( stats.m_median );

    reply->set_color_box( colormode() == rtimv::colormode::minmaxbox );
    reply->set_color_box_i0( colorBox_i0() );
    reply->set_color_box_i1( colorBox_i1() );
    reply->set_color_box_j0( colorBox_j0() );
    reply->set_color_box_j1( colorBox_j1() );
    reply->set_color_box_min( colorBox_min() );
    reply->set_color_box_max( colorBox_max() );
}

void rtimvServerThread::schedulePendingImageService()
{
    if( m_servicePendingScheduled.exchange( true, std::memory_order_relaxed ) )
    {
        return;
    }

    emit servicePending();
}

void rtimvServerThread::emit_gotosleep()
{
    emit gotosleep();
}

void rtimvServerThread::sleep()
{
    if( asleep() || rpcActive() > 0 || pendingImageRequests() > 0 )
    {
        return;
    }

    m_foundation->m_imageTimer.stop();
    m_asleep.store( true, std::memory_order_relaxed );
    std::cout << rtimv::formatServerLogMessage(
                     m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "sleeping" )
              << '\n';
}

void rtimvServerThread::wakeup()
{
    m_foundation->m_imageTimer.start();
    m_asleep.store( false, std::memory_order_relaxed );
    std::cout << rtimv::formatServerLogMessage(
                     m_calledName, m_includeAppName, m_uri, image0OrUnknown( this ), "awake" )
              << '\n';
}
