/** \file rtimvClientBase.cpp
 * \brief Definitions for the rtimvClientBase class
 *
 */

#include "rtimvClientBase.hpp"
#include "rtimvLog.hpp"
#include "rtimvColorGRPC.hpp"
#include "rtimvFilterGRPC.hpp"
#include "rtimvScaleConfig.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>

#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <mx/ioutils/stringUtils.hpp>

// #define RTIMV_DEBUG_BREADCRUMB std::cerr << __FILE__ << " " << __LINE__ << "\n";
#define RTIMV_DEBUG_BREADCRUMB

namespace
{

constexpr int minImageRequestWindow = 1;
constexpr int maxImageRequestWindow = 128;
constexpr auto avgFrameRatePublishInterval = std::chrono::seconds( 1 );
constexpr auto shutdownRpcGracePeriod = std::chrono::milliseconds( 500 );

/// Parse a bool config target while preserving bare optional flags as true.
bool configBoolOption( mx::app::appConfigurator &config, const std::string &name )
{
    std::string value;
    config( value, name );

    if( value.empty() )
    {
        return true;
    }

    return mx::ioutils::stoT<bool>( value );
}

} // namespace

#define SHARED_CONN_LOCK_RET( rv )                                                                                     \
    sharedLockT connLock( m_connectedMutex );                                                                          \
    if( !m_connected )                                                                                                 \
    {                                                                                                                  \
        return rv;                                                                                                     \
    }

#define SHARED_CONN_LOCK SHARED_CONN_LOCK_RET( static_cast<void>( 0 ) )

#define REPORT_SERVER_DISCONNECTED                                                                                     \
    uint64_t connections = m_connections;                                                                              \
    connLock.unlock();                                                                                                 \
                                                                                                                       \
    uniqueLockT lock( m_connectedMutex );                                                                              \
                                                                                                                       \
    if( status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED && connections == m_connections )                   \
    {                                                                                                                  \
        m_connected = false;                                                                                           \
                                                                                                                       \
        std::cerr << formatBaseLogMessage( std::string( "Message from rtimvServer: " ) + status.error_message() )      \
                  << '\n';                                                                                             \
    }

rtimvClientBase::rtimvClientBase()
{
    m_foundation = new rtimvBaseObject( this, nullptr );
    m_foundation->m_connectionTimer.start( 1000 );
}

rtimvClientBase::~rtimvClientBase()
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );
        m_shuttingDown = true;
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_infoMutex );
        m_infoShuttingDown = true;
    }

    if( m_foundation )
    {
        if( m_foundation->thread() == QThread::currentThread() )
        {
            m_foundation->shutdown();
        }
        else
        {
            QMetaObject::invokeMethod( m_foundation, "shutdown", Qt::BlockingQueuedConnection );
        }
    }

    { // mutex scope
        std::unique_lock<std::mutex> lock( m_connectionRequestMutex );
        if( m_pendingConnectionRequest && m_connectionRpcPending )
        {
            m_pendingConnectionRequest->m_context.TryCancel();
        }
        m_connectionRequestCv.wait( lock, [this]() { return !m_connectionRpcPending; } );
        m_pendingConnectionRequest.reset();
    }

    { // mutex scope
        std::unique_lock<std::mutex> lock( m_imageRequestMutex );

        if( !m_inflightImageRequests.empty() )
        {
            const auto deadline = std::chrono::steady_clock::now() + shutdownRpcGracePeriod;

            while( !m_inflightImageRequests.empty() )
            {
                if( m_imageRequestCv.wait_until( lock, deadline ) == std::cv_status::timeout )
                {
                    break;
                }
            }
        }

        for( auto &[requestId, state] : m_inflightImageRequests )
        {
            static_cast<void>( requestId );
            if( state && state->m_context )
            {
                state->m_context->TryCancel();
            }
        }

        while( !m_inflightImageRequests.empty() )
        {
            if( m_imageRequestCv.wait_for( lock, std::chrono::seconds( 1 ) ) == std::cv_status::timeout )
            {
                std::cerr << formatBaseLogMessage( "waiting for ImagePlease callback during shutdown." ) << '\n';
            }
        }
    }

    { // mutex scope
        std::unique_lock<std::mutex> lock( m_infoMutex );
        if( m_pendingAgesRequest && m_pendingAgesRequest->m_context )
        {
            m_pendingAgesRequest->m_context->TryCancel();
        }
        for( const auto &state : m_pendingInfoRequests )
        {
            if( state && state->m_context )
            {
                state->m_context->TryCancel();
            }
        }

        const auto pending = [this]()
        {
            if( m_pendingAgesRequest )
            {
                return true;
            }
            for( const auto &state : m_pendingInfoRequests )
            {
                if( state )
                {
                    return true;
                }
            }
            return false;
        };

        while( pending() )
        {
            if( m_infoCv.wait_for( lock, std::chrono::seconds( 1 ) ) == std::cv_status::timeout )
            {
                std::cerr << formatBaseLogMessage( "waiting for info RPC callbacks during shutdown." ) << '\n';
            }
        }
    }

    { // mutex scope
        std::unique_lock<std::mutex> asyncLock( m_asyncRpcMutex );

        if( m_pingPending || m_getPixelPending || m_colorBoxPending || m_statsBoxPending || m_setColorstretchPending ||
            m_setMinScalePending || m_setMaxScalePending || m_globalStatsRpcPending || m_emptyRpcPending > 0 )
        {
            const auto deadline = std::chrono::steady_clock::now() + shutdownRpcGracePeriod;

            while( m_pingPending || m_getPixelPending || m_colorBoxPending || m_statsBoxPending ||
                   m_setColorstretchPending || m_setMinScalePending || m_setMaxScalePending ||
                   m_globalStatsRpcPending || m_emptyRpcPending > 0 )
            {
                if( m_asyncRpcCv.wait_until( asyncLock, deadline ) == std::cv_status::timeout )
                {
                    break;
                }
            }
        }

        if( m_GetPixelContext )
        {
            m_GetPixelContext->TryCancel();
        }

        if( m_ColorBoxContext )
        {
            m_ColorBoxContext->TryCancel();
        }

        if( m_StatsBoxContext )
        {
            m_StatsBoxContext->TryCancel();
        }

        if( m_SetColorstretchContext )
        {
            m_SetColorstretchContext->TryCancel();
        }

        if( m_SetMinScaleContext )
        {
            m_SetMinScaleContext->TryCancel();
        }

        if( m_SetMaxScaleContext )
        {
            m_SetMaxScaleContext->TryCancel();
        }

        if( m_PingContext )
        {
            m_PingContext->TryCancel();
        }

        if( m_pendingGlobalStats && m_globalStatsRpcPending )
        {
            m_pendingGlobalStats->m_context.TryCancel();
        }

        for( auto *context : m_emptyRpcContexts )
        {
            if( context )
            {
                context->TryCancel();
            }
        }
    }

    { // mutex scope
        std::unique_lock<std::mutex> lock( m_asyncRpcMutex );

        while( m_pingPending || m_getPixelPending || m_colorBoxPending || m_statsBoxPending ||
               m_setColorstretchPending || m_setMinScalePending || m_setMaxScalePending || m_globalStatsRpcPending ||
               m_emptyRpcPending > 0 )
        {
            if( m_asyncRpcCv.wait_for( lock, std::chrono::seconds( 1 ) ) == std::cv_status::timeout )
            {
                std::cerr << formatBaseLogMessage( "waiting for async unary RPC callbacks during shutdown." ) << '\n';
            }
        }
    }

    { // mutex scope
        std::unique_lock<std::mutex> lock( m_callbackActivityMutex );

        while( m_activeGrpcCallbacks > 0 )
        {
            if( m_callbackActivityCv.wait_for( lock, std::chrono::seconds( 1 ) ) == std::cv_status::timeout )
            {
                std::cerr << formatBaseLogMessage( "waiting for gRPC callback activity during shutdown." ) << '\n';
            }
        }
    }

    if( m_configReq )
    {
        delete m_configReq;
    }

    if( m_foundation )
    {
        if( m_foundation->thread() == QThread::currentThread() )
        {
            delete m_foundation;
        }
        else
        {
            m_foundation->deleteLater();
        }

        m_foundation = nullptr;
    }
}

void rtimvClientBase::beginGrpcCallbackActivity()
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_callbackActivityMutex );
        ++m_activeGrpcCallbacks;
    }
}

void rtimvClientBase::endGrpcCallbackActivity()
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_callbackActivityMutex );

        if( m_activeGrpcCallbacks == 0 )
        {
            std::cerr << formatBaseLogMessage( "bug: gRPC callback activity underflow during shutdown tracking." )
                      << '\n';
            return;
        }

        --m_activeGrpcCallbacks;
        // Notify while still holding the mutex so teardown cannot destroy the condition variable first.
        m_callbackActivityCv.notify_all();
    }
}

void rtimvClientBase::setupConfig()
{
    config.add( "server",
                "S",
                "server",
                mx::app::argType::Required,
                "",
                "server",
                false,
                "string",
                "IP address of the rtimv grpc server." );

    config.add(
        "port", "P", "port", mx::app::argType::Required, "", "port", false, "int", "Port of the rtimv grpc server." );

    config.add( "image.key",
                "",
                "image.key",
                mx::app::argType::Required,
                "image",
                "key",
                false,
                "string",
                "The main image key. Specifies the protocol, location, and name of the main image." );

    config.add( "dark.key",
                "",
                "dark.key",
                mx::app::argType::Required,
                "dark",
                "key",
                false,
                "string",
                "The dark image key. Specifies the protocol, location, and name of the dark image." );

    config.add( "mask.key",
                "",
                "mask.key",
                mx::app::argType::Required,
                "mask",
                "key",
                false,
                "string",
                "The mask image key. Specifies the protocol, location, and name of the mask image." );

    config.add( "satMask.key",
                "",
                "satMask.key",
                mx::app::argType::Required,
                "satMask",
                "key",
                false,
                "string",
                "The saturation mask image key. Specifies the protocol, location, "
                "and name of the saturation mask image." );

    config.add( "update.fps",
                "",
                "update.fps",
                mx::app::argType::Required,
                "update",
                "fps",
                false,
                "real",
                "Specify the image update timeout in FPS.  Overridden by update.timeout if set." );

    config.add( "update.timeout",
                "",
                "update.timeout",
                mx::app::argType::Required,
                "update",
                "timeout",
                false,
                "real",
                "Specify the image update timeout in ms.  Default is 50 ms (20 FPS). Overrides update.fps." );

    config.add( "update.cubeFPS",
                "",
                "update.cubeFPS",
                mx::app::argType::Required,
                "update",
                "cubeFPS",
                false,
                "real",
                "Specify the image cube update rate in FPS.  Default is 20 FPS." );

    config.add( "colorbar",
                "",
                "colorbar",
                mx::app::argType::Required,
                "",
                "colorbar",
                false,
                "string",
                "Set the startup colorbar. Valid values are grey, jet, hot, heat, bb, bone, red, green, and blue." );

    config.add( "quality",
                "",
                "quality",
                mx::app::argType::Required,
                "",
                "quality",
                false,
                "int",
                "JPEG transport quality for this remote image stream.  Range is 0 to 100." );

    config.add( "update.rollingStatsFrames",
                "",
                "update.rollingStatsFrames",
                mx::app::argType::Required,
                "update",
                "rollingStatsFrames",
                false,
                "int",
                "Specify the number of frames used for rolling averages of compression ratio and frame rate. "
                "Default is 10." );

    config.add( "update.imageWindow",
                "",
                "update.imageWindow",
                mx::app::argType::Required,
                "update",
                "imageWindow",
                false,
                "int",
                "Specify the target number of in-flight ImagePlease RPCs used to hide transport latency. "
                "Default is 10." );

    config.add( "autoscale",
                "",
                "autoscale",
                mx::app::argType::Optional,
                "",
                "autoscale",
                false,
                "bool",
                "Set autoscaling at startup. Bare --autoscale is true; also accepts =true or =false." );

    rtimv::setupScaleLimitsConfig( config );

    config.add( "darksub",
                "",
                "darksub",
                mx::app::argType::Optional,
                "",
                "darksub",
                false,
                "bool",
                "Set dark subtraction at startup. Bare --darksub is true; also accepts =true or =false. "
                "If a dark is supplied, darksub is otherwise on." );

    config.add( "mask",
                "",
                "mask",
                mx::app::argType::Required,
                "",
                "mask",
                false,
                "bool",
                "Set ordinary image masking at startup. Use --mask=true or =false. "
                "If a mask is supplied, masking is otherwise on. Independent of stats.global and stats.mask." );

    config.add( "satLevel",
                "",
                "satLevel",
                mx::app::argType::Required,
                "",
                "satLevel",
                false,
                "float",
                "The saturation level for this camera" );

    config.add( "masksat",
                "",
                "masksat",
                mx::app::argType::Optional,
                "",
                "masksat",
                false,
                "bool",
                "Set sat-masking at startup. Bare --masksat is true; also accepts =true or =false. "
                "If a saturation mask is supplied, masksat is otherwise on." );

    config.add( "stats.global",
                "",
                "stats.global",
                mx::app::argType::Required,
                "stats",
                "global",
                false,
                "bool",
                "Enable global statistics at startup. Use --stats.global=true or =false. "
                "Default is false unless enabled by the server configuration." );

    config.add( "stats.mask",
                "",
                "stats.mask",
                mx::app::argType::Required,
                "stats",
                "mask",
                false,
                "bool",
                "Restrict global statistics to pixels where the ordinary mask equals 1. "
                "Default is true unless disabled by the server configuration." );

    config.add( "mzmq.always",
                "Z",
                "mzmq.always",
                mx::app::argType::Optional,
                "mzmq",
                "always",
                false,
                "bool",
                "Set whether milkzmq is the protocol for bare image names. Bare --mzmq.always is true; "
                "also accepts =true or =false. Note that local shmims can not be used if this is set." );

    config.add( "mzmq.server",
                "s",
                "mzmq.server",
                mx::app::argType::Required,
                "mzmq",
                "server",
                false,
                "string",
                "The default server for milkzmq.  The default default is localhost.  This will be overridden by an "
                "image specific server specified in a key." );

    config.add( "mzmq.port",
                "p",
                "mzmq.port",
                mx::app::argType::Required,
                "mzmq",
                "port",
                false,
                "int",
                "The default port for milkzmq.  The default default is 5556.  This will be overridden by an image "
                "specific port specified in a key." );

    config.add( "log.appname",
                "",
                "log.appname",
                mx::app::argType::Required,
                "log",
                "appname",
                false,
                "bool",
                "Set true/false to include/exclude called-name in log prefixes." );

    config.add( "no-log-appname",
                "",
                "no-log-appname",
                mx::app::argType::True,
                "log",
                "no-appname",
                false,
                "bool",
                "Disable called-name in log prefixes." );
}

void rtimvClientBase::loadConfig()
{
    std::vector<std::string> imageNames( 4 );

    if( m_configReq )
    {
        delete m_configReq;
    }

    m_configReq = new remote_rtimv::Config;

    std::string configFile;
    config( configFile, "config" );
    if( configFile != "" )
    {
        m_configReq->set_file( configFile );
    }

    config( m_server, "server" );
    config( m_port, "port" );

    m_calledName = QCoreApplication::applicationName().toStdString();
    if( m_calledName.empty() )
    {
        m_calledName = "rtimvClient";
    }

    if( config.isSet( "log.appname" ) )
    {
        config( m_logAppName, "log.appname" );
    }

    if( config.isSet( "no-log-appname" ) )
    {
        bool noLogAppName = false;
        config( noLogAppName, "no-log-appname" );
        if( noLogAppName )
        {
            m_logAppName = false;
        }
    }

    std::string imKey;
    config( imKey, "image.key" );
    if( imKey != "" )
    {
        m_configReq->set_image_key( imKey );
        imageNames[0] = imKey;
    }

    std::string darkKey;
    config( darkKey, "dark.key" );
    if( darkKey != "" )
    {
        m_configReq->set_dark_key( darkKey );
        imageNames[1] = darkKey;
    }

    std::string flatKey;
    config( flatKey, "flat.key" );
    if( flatKey != "" )
    {
        m_configReq->set_flat_key( flatKey );
    }

    std::string maskKey;
    config( maskKey, "mask.key" );
    if( maskKey != "" )
    {
        m_configReq->set_mask_key( maskKey );
        imageNames[2] = maskKey;
    }

    std::string satMaskKey;
    config( satMaskKey, "satMask.key" );
    if( satMaskKey != "" )
    {
        m_configReq->set_sat_mask_key( satMaskKey );
        imageNames[3] = satMaskKey;
    }

    // The command line always overrides the config
    if( config.nonOptions.size() > 0 )
    {
        m_configReq->set_image_key( config.nonOptions[0] );
        imageNames[0] = config.nonOptions[0];
    }

    if( config.nonOptions.size() > 1 )
    {
        m_configReq->set_dark_key( config.nonOptions[1] );
        imageNames[1] = config.nonOptions[1];
        // darkKey = config.nonOptions[1]
    }

    if( config.nonOptions.size() > 2 )
    {
        m_configReq->set_mask_key( config.nonOptions[2] );
        imageNames[2] = config.nonOptions[2];
    }

    if( config.nonOptions.size() > 3 )
    {
        m_configReq->set_flat_key( config.nonOptions[3] );
    }

    if( config.nonOptions.size() > 4 )
    {
        m_configReq->set_sat_mask_key( config.nonOptions[4] );
        imageNames[3] = config.nonOptions[4];
    }

    m_imageNames = imageNames;

    if( m_configReq->file() == "" && m_configReq->image_key() == "" )
    {
        if( doHelp )
        {
            help();

            throw std::runtime_error( "help" );
        }
        else
        {
            throw std::runtime_error( "rtimv: No remote config file or valid image specified, so chickening out and "
                                      "refusing to start.  Use -h for help." );
        }
    }

    // Now load remaining options, respecting coded defaults.

    // get timeouts.
    if( config.isSet( "update.fps" ) )
    {
        float fps = -999;
        config( fps, "update.fps" );

        if( fps > 0 ) // fps sets m_imageTimeout
        {
            m_configReq->set_update_timeout( std::round( 1000. / fps ) );
            m_configReq->set_update_timeout_set( true );
        }
    }

    // but update.timeout can override it
    if( config.isSet( "update.timeout" ) )
    {
        uint32_t updateTimeout;
        config( updateTimeout, "update.timeout" );
        m_configReq->set_update_timeout( updateTimeout );
        m_configReq->set_update_timeout_set( true );
    }

    if( config.isSet( "update.cubeFPS" ) )
    {
        float cubeFPS;
        config( cubeFPS, "update.cubeFPS" );
        m_configReq->set_update_cube_fps( cubeFPS );
        m_configReq->set_update_cube_fps_set( true );
    }

    if( config.isSet( "colorbar" ) )
    {
        std::string colorbarName;
        config( colorbarName, "colorbar" );
        std::transform( colorbarName.begin(),
                        colorbarName.end(),
                        colorbarName.begin(),
                        []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );

        rtimv::colorbar cb;
        if( !rtimv::colorbarFromString( cb, colorbarName ) )
        {
            throw std::runtime_error( "rtimvClient: invalid colorbar '" + colorbarName + "'" );
        }

        m_configReq->set_colorbar( rtimv::colorbar2grpc( cb ) );
        m_configReq->set_colorbar_set( true );
    }

    if( config.isSet( "quality" ) )
    {
        int quality;
        config( quality, "quality" );
        quality = std::clamp( quality, 0, 100 );
        m_configReq->set_quality( quality );
        m_configReq->set_quality_set( true );
    }

    if( config.isSet( "update.rollingStatsFrames" ) )
    {
        config( m_rollingStatsFrames, "update.rollingStatsFrames" );
        if( m_rollingStatsFrames < 1 )
        {
            m_rollingStatsFrames = 1;
        }
    }

    if( config.isSet( "update.imageWindow" ) )
    {
        int imageWindow{ 10 };
        config( imageWindow, "update.imageWindow" );
        m_targetImageWindow =
            static_cast<size_t>( std::clamp( imageWindow, minImageRequestWindow, maxImageRequestWindow ) );
    }

    if( config.isSet( "autoscale" ) )
    {
        bool autoscale = configBoolOption( config, "autoscale" );
        m_configReq->set_autoscale( autoscale );
        m_configReq->set_autoscale_set( true );
    }

    const auto scale = rtimv::loadScaleLimitsConfig( config );
    if( scale.m_min )
    {
        m_configReq->set_min_scale_data_set( true );
        m_configReq->set_min_scale_data( *scale.m_min );
    }
    if( scale.m_max )
    {
        m_configReq->set_max_scale_data_set( true );
        m_configReq->set_max_scale_data( *scale.m_max );
    }

    if( config.isSet( "darksub" ) )
    {
        bool darksub = configBoolOption( config, "darksub" );
        m_configReq->set_darksub( darksub );
        m_configReq->set_darksub_set( true );
    }

    if( config.isSet( "mask" ) )
    {
        bool mask = false;
        config( mask, "mask" );
        m_configReq->set_apply_mask( mask );
        m_configReq->set_apply_mask_set( true );
    }

    if( config.isSet( "satLevel" ) )
    {
        float satlevel;
        config( satlevel, "satLevel" );
        m_configReq->set_satlevel( satlevel );
        m_configReq->set_satlevel_set( true );
    }

    if( config.isSet( "masksat" ) )
    {
        bool masksat = configBoolOption( config, "masksat" );
        m_configReq->set_mask_sat( masksat );
        m_configReq->set_mask_sat_set( true );
    }

    if( config.isSet( "stats.global" ) )
    {
        bool enabled = false;
        config( enabled, "stats.global" );
        { // mutex scope
            std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
            m_globalStatsHaveIntent = true;
            m_globalStatsDesired = enabled;
        }
    }

    if( config.isSet( "stats.mask" ) )
    {
        bool useMask = true;
        config( useMask, "stats.mask" );
        { // mutex scope
            std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
            m_globalStatsHaveMaskIntent = true;
            m_globalStatsMaskDesired = useMask;
        }
    }

    // Set up milkzmq

    if( config.isSet( "mzmq.always" ) )
    {
        bool mzmqalways = configBoolOption( config, "mzmq.always" );
        m_configReq->set_mzmq_always( mzmqalways );
        m_configReq->set_mzmq_always_set( true );
    }

    if( config.isSet( "mzmq.server" ) )
    {
        std::string mzmqServer;
        config( mzmqServer, "mzmq.server" );
        m_configReq->set_mzmq_server( mzmqServer );
    }

    if( config.isSet( "mzmq.port" ) )
    {
        uint32_t port;
        config( port, "mzmq.port" );
        m_configReq->set_mzmq_port( port );
        m_configReq->set_mzmq_port_set( true );
    }

    std::string target_str = std::format( "{}:{}", m_server, m_port );

    std::shared_ptr<grpc::Channel> channel( grpc::CreateChannel( target_str, grpc::InsecureChannelCredentials() ) );
    stub_ = remote_rtimv::rtimv::NewStub( channel );
}

void rtimvClientBase::startup()
{
    if( m_foundation )
    {
        // Defer initial connection so window construction is never blocked by Configure().
        QMetaObject::invokeMethod( m_foundation, "reconnect", Qt::QueuedConnection );
    }
}

bool rtimvClientBase::connected()
{
    sharedLockT lock( m_connectedMutex );
    return m_connected;
}

std::string rtimvClientBase::logImage0() const
{
    if( m_imageNames.size() > 0 && !m_imageNames[0].empty() )
    {
        return m_imageNames[0];
    }

    if( m_configReq && !m_configReq->image_key().empty() )
    {
        return m_configReq->image_key();
    }

    return "unknown";
}

std::string rtimvClientBase::formatBaseLogMessage( std::string_view message ) const
{
    rtimv::logContext ctx;
    ctx.calledName = m_calledName;
    ctx.image0 = logImage0();
    ctx.clientId = m_clientId;
    ctx.includeAppName = m_logAppName;
    ctx.includeClient = true;

    return rtimv::formatLogMessage( ctx, message );
}

void rtimvClientBase::reconnect()
{
    if( m_shuttingDown || !stub_ )
    {
        return;
    }

    { // mutex scope
        sharedLockT lock( m_connectedMutex );
        if( m_connected )
        {
            lock.unlock();
            dispatchPingAsync();
            return;
        }
    }

    updateAge();
    dispatchConnectionRequest( connectionPhase::probe );
}

void rtimvClientBase::Configure()
{
    dispatchConnectionRequest( connectionPhase::configure );
}

void rtimvClientBase::updateImageNamesFromServer( uint32_t image )
{
    dispatchConnectionRequest( connectionPhase::imageName, image );
}

void rtimvClientBase::dispatchConnectionRequest( connectionPhase phase, uint32_t image )
{
    auto state = std::make_shared<connectionRequestState>();
    state->m_phase = phase;
    state->m_nameRequest.set_image( image );
    state->m_context.set_deadline( std::chrono::system_clock::now() + ( phase == connectionPhase::configure
                                                                            ? std::chrono::seconds( 10 )
                                                                            : std::chrono::seconds( 2 ) ) );

    { // mutex scope
        uniqueLockT connLock( m_connectedMutex );
        std::lock_guard<std::mutex> requestLock( m_connectionRequestMutex );
        if( m_shuttingDown || !stub_ || m_pendingConnectionRequest )
        {
            return;
        }

        if( phase != connectionPhase::imageName )
        {
            ++m_connections;
            m_connected = false;

            { // mutex scope
                std::lock_guard<std::mutex> imageLock( m_imageRequestMutex );
                m_completedImageReplies.clear();
                m_imagePipelinePrimed = false;
                for( const auto &[requestId, imageState] : m_inflightImageRequests )
                {
                    static_cast<void>( requestId );
                    imageState->m_context->TryCancel();
                }
            }
        }
        state->m_generation = m_connections;

        if( phase == connectionPhase::configure )
        {
            if( !m_configReq )
            {
                return;
            }
            state->m_configRequest = *m_configReq;

            { // mutex scope
                std::lock_guard<std::mutex> infoLock( m_infoMutex );
                for( auto &details : m_infoCache )
                {
                    details.clear();
                }
                for( auto &age : m_ageSamples )
                {
                    age = {};
                }
                m_lastAgePoll = {};
                m_lastPathPoll.fill( {} );
                if( m_pendingAgesRequest && m_pendingAgesRequest->m_context )
                {
                    m_pendingAgesRequest->m_context->TryCancel();
                }
                for( const auto &infoState : m_pendingInfoRequests )
                {
                    if( infoState && infoState->m_context )
                    {
                        infoState->m_context->TryCancel();
                    }
                }
            }
        }

        m_pendingConnectionRequest = state;
        m_connectionRpcPending = true;
    }

    auto callback = [this, state]( grpc::Status status ) { connectionRequest_callback( state, status ); };
    if( phase == connectionPhase::configure )
    {
        stub_->async()->Configure( &state->m_context, &state->m_configRequest, &state->m_configReply, callback );
    }
    else
    {
        stub_->async()->GetImageName( &state->m_context, &state->m_nameRequest, &state->m_nameReply, callback );
    }
}

void rtimvClientBase::connectionRequest_callback( std::shared_ptr<connectionRequestState> state, grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_connectionRequestMutex );
        state->m_status = status;
        m_connectionRpcPending = false;
        m_connectionRequestCv.notify_all();
    }

    if( !m_shuttingDown )
    {
        // The foundation slot checks its owner, including when shutdown precedes delivery of this event.
        QMetaObject::invokeMethod( m_foundation, "ConnectionReceived", Qt::QueuedConnection );
    }
}

void rtimvClientBase::ConnectionReceived()
{
    std::shared_ptr<connectionRequestState> state;
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_connectionRequestMutex );
        if( m_shuttingDown || m_connectionRpcPending || !m_pendingConnectionRequest )
        {
            return;
        }
        state = std::move( m_pendingConnectionRequest );
    }

    uniqueLockT connLock( m_connectedMutex );
    if( m_shuttingDown || state->m_generation != m_connections )
    {
        return;
    }

    if( state->m_phase == connectionPhase::probe )
    {
        connLock.unlock();
        if( state->m_status.ok() )
        {
            finishConnection();
        }
        else if( state->m_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION )
        {
            Configure();
        }
        // Transport errors leave the client disconnected until the next timer retry.
        return;
    }

    if( state->m_phase == connectionPhase::configure )
    {
        if( !state->m_status.ok() )
        {
            m_clientId.clear();
            m_connected = false;
            if( !m_connectionFailReported )
            {
                std::cerr << formatBaseLogMessage( state->m_status.error_message() ) << '\n';
                m_connectionFailReported = true;
            }
            return;
        }

        m_clientId = state->m_configReply.client_id();
        { // mutex scope
            std::lock_guard<std::mutex> imageLock( m_imageRequestMutex );
            m_lastCompressionRatio = 0;
            m_avgCompressionRatio = 0;
            m_avgFrameRate = 0;
            m_lastRttMs = 0;
            m_avgRttMs = 0;
            m_fpsRollingSum = 0;
            m_compressionRollingSum = 0;
            m_rttRollingSum = 0;
            m_recentFrameIntervals.clear();
            m_recentCompressionRatios.clear();
            m_recentRtts.clear();
            m_lastArrivalTime = std::chrono::steady_clock::time_point{};
            m_lastFrameRatePublishTime = std::chrono::steady_clock::time_point{};
        }
        connLock.unlock();
        updateImageNamesFromServer();
        return;
    }

    const uint32_t image = state->m_nameRequest.image();
    if( m_imageNames.size() < 4 )
    {
        m_imageNames.resize( 4 );
    }
    if( image < m_imageNames.size() && state->m_status.ok() && state->m_nameReply.valid() &&
        m_imageNames[image].empty() )
    {
        m_imageNames[image] = state->m_nameReply.name();
    }
    connLock.unlock();

    if( image < 3 )
    {
        updateImageNamesFromServer( image + 1 );
    }
    else
    {
        std::cerr << formatBaseLogMessage( std::format( "connected to {}:{}", m_server, m_port ) ) << '\n';
        finishConnection();
    }
}

void rtimvClientBase::finishConnection()
{
    { // mutex scope
        uniqueLockT connLock( m_connectedMutex );
        if( m_shuttingDown )
        {
            return;
        }
        m_connected = true;
        m_connectionFailReported = false;

        std::lock_guard<std::mutex> imageLock( m_imageRequestMutex );
        m_completedImageReplies.clear();
        m_lastAppliedResponseSerial = 0;
        m_imagePipelinePrimed = false;
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        m_globalStats = {};
        m_globalStatsSupported = false;
        m_globalStatsRpcUnsupported = false;
        m_globalStatsSent = false;
    }
    m_foundation->emit_globalStatsUpdated();

    // GUI work and new image dispatches must run after releasing the connection lock.
    m_foundation->emit_ImageNeeded();
}

void rtimvClientBase::ImagePlease()
{
    updateAge();

    SHARED_CONN_LOCK

    const uint64_t connectionGeneration = m_connections;

    std::vector<std::pair<uint64_t, std::shared_ptr<imageRequestState>>> requestsToDispatch;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );

        if( m_shuttingDown )
        {
            return;
        }

        const size_t targetWindow = m_imagePipelinePrimed ? m_targetImageWindow : 1;

        // Canceled requests from an earlier connection remain owned until their callbacks finish,
        // but must not consume credits from the new connection's image window.
        size_t currentRequests =
            std::count_if( m_inflightImageRequests.begin(),
                           m_inflightImageRequests.end(),
                           [connectionGeneration]( const auto &entry )
                           { return entry.second->m_connectionGeneration == connectionGeneration; } );

        while( currentRequests < targetWindow )
        {
            auto state = std::make_shared<imageRequestState>();
            state->m_context = std::make_unique<grpc::ClientContext>();
            state->m_context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 10000 ) );
            state->m_connectionGeneration = connectionGeneration;
            state->m_request.set_include_display_mask( true );
            state->m_request.set_mask_color_mode( rtimv::maskColorMode2grpc( m_maskColorMode ) );

            const uint64_t requestId = m_nextImageRequestId++;
            m_inflightImageRequests.emplace( requestId, state );
            requestsToDispatch.emplace_back( requestId, state );
            ++currentRequests;
        }
    }

    connLock.unlock();

    for( auto &[requestId, state] : requestsToDispatch )
    {
        dispatchImagePleaseAsync( requestId, state );
    }
}

void rtimvClientBase::dispatchImagePleaseAsync( uint64_t requestId, std::shared_ptr<imageRequestState> state )
{
    if( !state || !state->m_context )
    {
        return;
    }

    stub_->async()->ImagePlease( state->m_context.get(),
                                 &state->m_request,
                                 &state->m_reply,
                                 [this, requestId, state]( grpc::Status status )
                                 { this->ImagePlease_callback( requestId, state, status ); } );
}

void rtimvClientBase::dispatchPingAsync()
{
    bool isConnected{ false };

    { // mutex scope
        sharedLockT connLock( m_connectedMutex );
        isConnected = m_connected;
    }

    if( !isConnected || !stub_ )
    {
        return;
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( m_shuttingDown || m_pingPending )
        {
            return;
        }

        if( m_PingContext )
        {
            std::cerr << formatBaseLogMessage( std::format(
                             "bug: in dispatchPingAsync but PingContext is allocated {} {}", __FILE__, __LINE__ ) )
                      << '\n';
            return;
        }

        m_PingContext = new grpc::ClientContext;
        m_PingContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
        m_pingStartTime = std::chrono::steady_clock::now();
        m_pingPending = true;
    }

    stub_->async()->Ping(
        m_PingContext, &m_pingRequest, &m_pingReply, [this]( grpc::Status status ) { this->Ping_callback( status ); } );
}

void rtimvClientBase::requestPixelValue( uint32_t x, uint32_t y )
{
    sharedLockT connLock( m_connectedMutex );

    if( !m_connected )
    {
        if( m_foundation )
        {
            m_foundation->emit_pixelValueUpdated( x, y, 0, false );
        }
        return;
    }

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    m_getPixelX = x;
    m_getPixelY = y;

    if( m_getPixelPending )
    {
        m_getPixelQueued = true;
        return;
    }

    if( m_GetPixelContext )
    {
        std::cerr << formatBaseLogMessage( std::format(
                         "bug: in requestPixelValue but GetPixelContext is allocated {} {}", __FILE__, __LINE__ ) )
                  << '\n';
        return;
    }

    m_getPixelRequest.set_x( m_getPixelX );
    m_getPixelRequest.set_y( m_getPixelY );
    m_getPixelInflightX = m_getPixelX;
    m_getPixelInflightY = m_getPixelY;

    m_GetPixelContext = new grpc::ClientContext;
    m_GetPixelContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );

    m_getPixelPending = true;

    stub_->async()->GetPixel( m_GetPixelContext,
                              &m_getPixelRequest,
                              &m_getPixelReply,
                              [this]( grpc::Status status ) { this->GetPixel_callback( status ); } );
}

void rtimvClientBase::requestColorBoxValues()
{
    sharedLockT connLock( m_connectedMutex );

    if( !m_connected )
    {
        if( m_foundation )
        {
            m_foundation->emit_colorBoxUpdated(
                m_colorBox_i0, m_colorBox_i1, m_colorBox_j0, m_colorBox_j1, 0, 0, false );
        }
        return;
    }

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    auto &request = m_queuedColorModeRequest.emplace<remote_rtimv::Box>();
    request.mutable_upper_left()->set_x( m_colorBox_i0 );
    request.mutable_upper_left()->set_y( m_colorBox_j0 );
    request.mutable_lower_right()->set_x( m_colorBox_i1 );
    request.mutable_lower_right()->set_y( m_colorBox_j1 );

    mtxL_dispatchColorModeRequest();
}

void rtimvClientBase::mtxL_dispatchColorModeRequest()
{
    if( m_colorBoxPending || std::holds_alternative<std::monostate>( m_queuedColorModeRequest ) )
    {
        return;
    }

    if( m_ColorBoxContext )
    {
        std::cerr << formatBaseLogMessage(
                         std::format( "bug: in mtxL_dispatchColorModeRequest but ColorBoxContext is allocated {} {}",
                                      __FILE__,
                                      __LINE__ ) )
                  << '\n';
        return;
    }

    m_ColorBoxContext = new grpc::ClientContext;
    m_ColorBoxContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    m_colorBoxPending = true;

    if( auto *box = std::get_if<remote_rtimv::Box>( &m_queuedColorModeRequest ) )
    {
        m_colorBoxRequestHasGeometry = true;
        m_colorBoxRequest = std::move( *box );
        m_queuedColorModeRequest = std::monostate{};
        stub_->async()->ColorBox( m_ColorBoxContext,
                                  &m_colorBoxRequest,
                                  &m_colorBoxReply,
                                  [this]( grpc::Status status ) { this->ColorBox_callback( status ); } );
    }
    else
    {
        m_colorBoxRequestHasGeometry = false;
        auto request = std::make_shared<remote_rtimv::ColormodeRequest>();
        auto response = std::make_shared<remote_rtimv::ColormodeResponse>();
        request->set_colormode( rtimv::colormode2grpc( std::get<rtimv::colormode>( m_queuedColorModeRequest ) ) );
        m_queuedColorModeRequest = std::monostate{};
        stub_->async()->SetColormode( m_ColorBoxContext,
                                      request.get(),
                                      response.get(),
                                      [this, request, response]( grpc::Status status )
                                      { this->ColorBox_callback( status ); } );
    }
}

void rtimvClientBase::requestStatsBoxValues()
{
    sharedLockT connLock( m_connectedMutex );

    if( !m_connected )
    {
        if( m_foundation )
        {
            m_foundation->emit_statsBoxUpdated(
                m_statsBox_i0, m_statsBox_i1, m_statsBox_j0, m_statsBox_j1, 0, 0, 0, 0, false );
        }
        return;
    }

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    if( m_statsBoxPending )
    {
        m_statsBoxQueued = true;
        return;
    }

    if( m_StatsBoxContext )
    {
        std::cerr << formatBaseLogMessage( std::format(
                         "bug: in requestStatsBoxValues but StatsBoxContext is allocated {} {}", __FILE__, __LINE__ ) )
                  << '\n';
        return;
    }

    m_statsBoxRequest.mutable_upper_left()->set_x( m_statsBox_i0 );
    m_statsBoxRequest.mutable_upper_left()->set_y( m_statsBox_j0 );
    m_statsBoxRequest.mutable_lower_right()->set_x( m_statsBox_i1 );
    m_statsBoxRequest.mutable_lower_right()->set_y( m_statsBox_j1 );

    m_statsBoxInflight_i0 = m_statsBox_i0;
    m_statsBoxInflight_i1 = m_statsBox_i1;
    m_statsBoxInflight_j0 = m_statsBox_j0;
    m_statsBoxInflight_j1 = m_statsBox_j1;

    m_StatsBoxContext = new grpc::ClientContext;
    m_StatsBoxContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );

    m_statsBoxPending = true;

    stub_->async()->StatsBox( m_StatsBoxContext,
                              &m_statsBoxRequest,
                              &m_statsBoxReply,
                              [this]( grpc::Status status ) { this->StatsBox_callback( status ); } );
}

void rtimvClientBase::ImageReceived()
{
    remote_rtimv::Image grpcImage;
    bool haveImageReply{ false };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );
        if( m_shuttingDown )
        {
            return;
        }

        if( m_completedImageReplies.empty() )
        {
            return;
        }

        auto newestReplyIt = m_completedImageReplies.begin();
        for( auto replyIt = m_completedImageReplies.begin(); replyIt != m_completedImageReplies.end(); ++replyIt )
        {
            if( replyIt->response_serial() >= newestReplyIt->response_serial() )
            {
                newestReplyIt = replyIt;
            }
        }

        if( newestReplyIt->response_serial() > m_lastAppliedResponseSerial )
        {
            grpcImage = std::move( *newestReplyIt );
            m_lastAppliedResponseSerial = grpcImage.response_serial();
            haveImageReply = true;
        }

        m_completedImageReplies.clear();
    }

    if( !haveImageReply )
    {
        m_foundation->emit_ImageNeeded();
        return;
    }

    uint32_t nx = grpcImage.nx();
    uint32_t ny = grpcImage.ny();
    uint32_t nz = grpcImage.nz();
    uint32_t imageNo = grpcImage.no();
    float fpsEst = grpcImage.fps();
    double imageTime = grpcImage.atime();
    uint32_t saturated = grpcImage.saturated();
    uint32_t sourceBytesPerPixel = grpcImage.source_bytes_per_pixel();
    float minsc = grpcImage.min_scale_data();
    float maxsc = grpcImage.max_scale_data();
    float minim = grpcImage.min_image_data();
    float maxim = grpcImage.max_image_data();
    int imageTimeout = grpcImage.image_timeout();
    int quality = grpcImage.quality();

    remote_rtimv::Colorbar colorbar = grpcImage.colorbar();
    remote_rtimv::Colormode colormode = grpcImage.colormode();
    remote_rtimv::Colorstretch stretch = grpcImage.colorstretch();

    bool autoScale = grpcImage.autoscale();
    bool subtractDark = grpcImage.subtract_dark();
    bool applyMask = grpcImage.apply_mask();
    bool applySatMask = grpcImage.apply_sat_mask();
    remote_rtimv::HPFilter hpFilter = grpcImage.hp_filter();
    float hpfFW = grpcImage.hpf_fw();
    bool applyHPFilter = grpcImage.apply_hp_filter();
    remote_rtimv::LPFilter lpFilter = grpcImage.lp_filter();
    float lpfFW = grpcImage.lpf_fw();
    bool applyLPFilter = grpcImage.apply_lp_filter();
    bool applyMTF = grpcImage.apply_mtf();
    bool statsBox = grpcImage.stats_box();
    uint32_t statsBox_i0 = grpcImage.stats_box_i0();
    uint32_t statsBox_i1 = grpcImage.stats_box_i1();
    uint32_t statsBox_j0 = grpcImage.stats_box_j0();
    uint32_t statsBox_j1 = grpcImage.stats_box_j1();
    float statsBox_min = grpcImage.stats_box_min();
    float statsBox_max = grpcImage.stats_box_max();
    float statsBox_mean = grpcImage.stats_box_mean();
    float statsBox_median = grpcImage.stats_box_median();
    bool colorBox = grpcImage.color_box();
    uint32_t colorBox_i0 = grpcImage.color_box_i0();
    uint32_t colorBox_i1 = grpcImage.color_box_i1();
    uint32_t colorBox_j0 = grpcImage.color_box_j0();
    uint32_t colorBox_j1 = grpcImage.color_box_j1();
    float colorBox_min = grpcImage.color_box_min();
    float colorBox_max = grpcImage.color_box_max();
    int cubeDir = grpcImage.cube_dir();
    bool hasImagePayload{ false };
    size_t compressedBytes{ 0 };

    // Always have at least one pixel.
    if( nx == 0 )
    {
        nx = 1;
    }

    if( ny == 0 )
    {
        ny = 1;
    }

    if( nz == 0 )
    {
        nz = 1;
    }

    if( !m_qim )
    {
        m_qim = new QImage;
    }

    if( grpcImage.image().size() > 0 )
    {
        compressedBytes = static_cast<size_t>( grpcImage.image().size() );
        hasImagePayload = m_qim->loadFromData(
            reinterpret_cast<const uchar *>( grpcImage.image().data() ), grpcImage.image().size(), "jpeg" );
        m_displayMask.clear();
        m_adaptiveMaskColor = QColor{};
        if( hasImagePayload && m_qim->width() == nx && m_qim->height() == ny )
        {
            using bitIndexT = decltype( m_displayMask.size() );
            const uint64_t pixelCount = static_cast<uint64_t>( nx ) * ny;
            const auto &mask = grpcImage.display_mask();
            if( !mask.empty() && pixelCount <= static_cast<uint64_t>( std::numeric_limits<bitIndexT>::max() ) &&
                mask.size() == ( pixelCount + 7 ) / 8 )
            {
                m_displayMask = QBitArray::fromBits( mask.data(), static_cast<bitIndexT>( pixelCount ) );
                if( m_maskColorMode != rtimv::maskColorMode::fixed && grpcImage.adaptive_mask_color() != 0 )
                {
                    m_adaptiveMaskColor = QColor::fromRgb( grpcImage.adaptive_mask_color() );
                }
            }
        }
    }

    std::shared_mutex dummy; // Used just to satisfy the requirement, not needed
    uniqueLockT ulock( dummy );

    if( m_qim->width() != nx || m_qim->height() != ny )
    {
    }

    bool resized = false;

    m_nz = nz;
    m_foundation->emit_nzUpdated( m_nz );

    if( nx != m_nx || ny != m_ny )
    {
        m_nx = nx;
        m_ny = ny;
        mtxL_postSetImsize( ulock );

        resized = true;
    }

    m_fpsEst = fpsEst;
    updateRollingTransportStats( nx, ny, compressedBytes, sourceBytesPerPixel, hasImagePayload );
    m_imageTime = imageTime;
    m_imageNo = imageNo;
    m_saturated = saturated;
    m_minImageData = minim;
    m_maxImageData = maxim;
    m_minScaleData = minsc;
    m_maxScaleData = maxsc;

    bool sendQueuedMinScale{ false };
    float nextMinScale{ 0 };
    bool sendQueuedMaxScale{ false };
    float nextMaxScale{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> asyncLock( m_asyncRpcMutex );

        const auto scaleMatched = []( float a, float b )
        {
            const float norm = std::max( std::fabs( a ), std::fabs( b ) );
            const float tol = 1e-5f * std::max( 1.0f, norm );
            return std::fabs( a - b ) <= tol;
        };

        if( m_setMinScaleAwaitImage )
        {
            if( !scaleMatched( m_minScaleData, m_setMinScalePrevAtSend ) ||
                scaleMatched( m_minScaleData, m_setMinScaleInflight ) )
            {
                m_setMinScaleAwaitImage = false;
                if( m_setMinScaleQueued && !m_setMinScalePending && !m_shuttingDown )
                {
                    sendQueuedMinScale = true;
                    nextMinScale = m_setMinScaleDesired;
                    m_setMinScaleQueued = false;
                }
            }
        }

        if( m_setMaxScaleAwaitImage )
        {
            if( !scaleMatched( m_maxScaleData, m_setMaxScalePrevAtSend ) ||
                scaleMatched( m_maxScaleData, m_setMaxScaleInflight ) )
            {
                m_setMaxScaleAwaitImage = false;
                if( m_setMaxScaleQueued && !m_setMaxScalePending && !m_shuttingDown )
                {
                    sendQueuedMaxScale = true;
                    nextMaxScale = m_setMaxScaleDesired;
                    m_setMaxScaleQueued = false;
                }
            }
        }
    }

    m_colorbar = rtimv::grpc2colorbar( colorbar );
    m_colormode = rtimv::grpc2colormode( colormode );
    m_stretch = rtimv::grpc2stretch( stretch );

    m_autoScale = autoScale;

    m_subtractDark = subtractDark;
    m_applyMask = applyMask;
    m_applySatMask = applySatMask;
    rtimv::hpFilter hp = rtimv::grpc2hpFilter( hpFilter );
    if( hp != static_cast<rtimv::hpFilter>( -1 ) )
    {
        m_hpFilter = hp;
    }
    m_hpfFW = hpfFW;
    m_applyHPFilter = applyHPFilter;
    rtimv::lpFilter lp = rtimv::grpc2lpFilter( lpFilter );
    if( lp != static_cast<rtimv::lpFilter>( -1 ) )
    {
        m_lpFilter = lp;
    }
    m_lpfFW = lpfFW;
    m_applyLPFilter = applyLPFilter;
    m_applyMTF = applyMTF;
    m_statsBox = statsBox;
    m_statsBox_i0 = statsBox_i0;
    m_statsBox_i1 = statsBox_i1;
    m_statsBox_j0 = statsBox_j0;
    m_statsBox_j1 = statsBox_j1;
    m_statsBox_min = statsBox_min;
    m_statsBox_max = statsBox_max;
    m_statsBox_mean = statsBox_mean;
    m_statsBox_median = statsBox_median;
    m_colorBox_i0 = colorBox_i0;
    m_colorBox_i1 = colorBox_i1;
    m_colorBox_j0 = colorBox_j0;
    m_colorBox_j1 = colorBox_j1;
    m_colorBox_min = colorBox_min;
    m_colorBox_max = colorBox_max;
    bool imageTimeoutChanged = false;
    if( m_imageTimeout != imageTimeout )
    {
        m_imageTimeout = imageTimeout;
        imageTimeoutChanged = true;
    }

    m_quality = quality;
    if( m_cubeDir != cubeDir )
    {
        m_cubeDir = cubeDir;
        m_foundation->emit_cubeDirUpdated( m_cubeDir );
    }

    receiveGlobalStats( grpcImage );

    m_foundation->emit_statsBoxUpdated( m_statsBox_i0,
                                        m_statsBox_i1,
                                        m_statsBox_j0,
                                        m_statsBox_j1,
                                        m_statsBox_min,
                                        m_statsBox_max,
                                        m_statsBox_mean,
                                        m_statsBox_median,
                                        m_statsBox );

    m_foundation->emit_colorBoxUpdated(
        m_colorBox_i0, m_colorBox_i1, m_colorBox_j0, m_colorBox_j1, m_colorBox_min, m_colorBox_max, colorBox );

    if( hasImagePayload )
    {
        receiveImageState( grpcImage );
        mtxL_postRecolor( ulock );

        ulock.unlock();
        sharedLockT slock( dummy );
        mtxL_postChangeImdata( slock );
    }
    else
    {
        ulock.unlock();
    }

    if( resized && hasImagePayload )
    {
        // Always switch to zoom 1 after a resize occurs
        zoomLevel( 1 );
    }

    if( imageTimeoutChanged )
    {
        setCurrImageTimeout();
    }

    updateFPS();

    if( sendQueuedMinScale )
    {
        minScaleData( nextMinScale );
    }

    if( sendQueuedMaxScale )
    {
        maxScaleData( nextMaxScale );
    }

    // We always go on and get the next one
    m_foundation->emit_ImageNeeded();
}

void rtimvClientBase::Ping_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool shuttingDown{ false };
    bool disconnect{ false };
    bool updateRtt{ false };
    uint64_t connections{ 0 };
    double rttMs{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( !m_pingPending )
        {
            std::cerr << formatBaseLogMessage( "bug: in Ping_callback but pingPending is false" ) << '\n';
            return;
        }

        if( status.ok() )
        {
            const std::chrono::duration<double, std::milli> dt = std::chrono::steady_clock::now() - m_pingStartTime;
            rttMs = dt.count();
            updateRtt = true;
        }
        else if( status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED )
        {
            disconnect = true;
        }

        contextHolder.reset( m_PingContext );
        m_PingContext = nullptr;

        m_pingPending = false;
        shuttingDown = m_shuttingDown;
    }

    m_asyncRpcCv.notify_all();

    if( shuttingDown )
    {
        return;
    }

    if( updateRtt )
    {
        updateRollingRttStats( rttMs );
    }

    if( !disconnect )
    {
        return;
    }

    { // mutex scope
        sharedLockT connLock( m_connectedMutex );
        connections = m_connections;
    }

    uniqueLockT lock( m_connectedMutex );
    if( connections == m_connections )
    {
        m_connected = false;
        std::cerr << formatBaseLogMessage( std::string( "Message from rtimvServer: " ) + status.error_message() )
                  << '\n';
    }
}

void rtimvClientBase::ImagePlease_callback( uint64_t requestId,
                                            std::shared_ptr<imageRequestState> state,
                                            grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );

    int action = -1;
    int retryMs = 0;
    bool shuttingDown = false;
    bool disconnected = false;
    bool staleConnection = false;

    sharedLockT connLock( m_connectedMutex );
    const uint64_t currentConnections = m_connections;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );

        auto requestIt = m_inflightImageRequests.find( requestId );
        if( requestIt == m_inflightImageRequests.end() )
        {
            std::cerr << formatBaseLogMessage( std::format(
                             "bug: in ImagePlease_callback missing request {} {} {}", requestId, __FILE__, __LINE__ ) )
                      << '\n';
            return;
        }

        staleConnection = ( state && state->m_connectionGeneration != currentConnections );

        // Act upon its status.
        if( staleConnection )
        {
        }
        else if( status.ok() )
        {
            if( state && state->m_reply.status() == remote_rtimv::IMAGE_STATUS_VALID )
            {
                action = 0;
                m_imageRetryBackoffMs = 500;
                m_imagePipelinePrimed = true;
                m_completedImageReplies.push_back( std::move( state->m_reply ) );
            }
            else if( state && state->m_reply.status() == remote_rtimv::IMAGE_STATUS_NO_IMAGE )
            {
                action = 1;
                m_imagePipelinePrimed = false;
                m_imageRetryBackoffMs = std::min( 5000, std::max( 1000, m_imageRetryBackoffMs ) * 2 );
                retryMs = m_imageRetryBackoffMs;
            }
            else if( state && state->m_reply.status() == remote_rtimv::IMAGE_STATUS_TIMEOUT )
            {
                action = 3;
            }
            else if( state && state->m_reply.status() == remote_rtimv::IMAGE_STATUS_NOT_CONFIGURED )
            {
            }
            else if( state && state->m_reply.status() == remote_rtimv::IMAGE_STATUS_ERROR )
            {
            }
        }
        else
        {
            if( status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED )
            {
                // Under heavy server load this can be transient; continue polling without forcing reconnect.
                action = 2;
            }
            else
            {
                disconnected = true;
            }
        }

        m_inflightImageRequests.erase( requestIt );
        shuttingDown = m_shuttingDown;
    }

    m_imageRequestCv.notify_all();

    connLock.unlock();

    if( disconnected && !staleConnection )
    {
        uniqueLockT lock( m_connectedMutex );
        if( currentConnections == m_connections )
        {
            m_connected = false;
            if( !( shuttingDown && status.error_code() == grpc::StatusCode::CANCELLED ) )
            {
                std::cerr << formatBaseLogMessage( std::string( "Message from rtimvServer: " ) +
                                                   status.error_message() )
                          << '\n';
            }
        }
    }

    if( shuttingDown )
    {
        return;
    }

    auto scheduleImageRetry = [this]( int ms )
    {
        if( !m_foundation )
        {
            return;
        }

        QMetaObject::invokeMethod( m_foundation, "scheduleImagePlease", Qt::QueuedConnection, Q_ARG( int, ms ) );
    };

    if( action == 0 )
    {
        m_foundation->emit_ImageWaiting();
    }
    else if( action == 1 )
    {
        QMetaObject::invokeMethod(
            m_foundation, "GlobalStatsUnavailable", Qt::QueuedConnection, Q_ARG( qulonglong, currentConnections ) );
        // Avoid a tight no-image polling loop.
        scheduleImageRetry( retryMs > 0 ? retryMs : 1000 );
    }
    else if( action == 2 )
    {
        // Deadline expired waiting on the server; retry without disconnect/reconfigure churn.
        m_foundation->emit_ImageNeeded();
    }
    else if( action == 3 )
    {
        // Replenish the credit window and keep waiting for the next fresh image/state update.
        m_foundation->emit_ImageNeeded();
    }

    // if action stays -1 we just return
}

void rtimvClientBase::GetPixel_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    uint32_t nextX{ 0 };
    uint32_t nextY{ 0 };
    uint32_t reqX{ 0 };
    uint32_t reqY{ 0 };
    float value{ 0 };
    bool valid{ false };

    { // mutex scope
        std::lock_guard<std::mutex> asyncLock( m_asyncRpcMutex );

        if( !m_getPixelPending )
        {
            std::cerr << formatBaseLogMessage( "bug: in GetPixel_callback but getPixelPending is false" ) << '\n';
            return;
        }

        reqX = m_getPixelInflightX;
        reqY = m_getPixelInflightY;

        if( status.ok() )
        {
            valid = m_getPixelReply.valid();
            if( valid )
            {
                value = m_getPixelReply.value();
            }
        }

        contextHolder.reset( m_GetPixelContext );
        m_GetPixelContext = nullptr;

        m_getPixelPending = false;
        queueNext = m_getPixelQueued && !m_shuttingDown;
        nextX = m_getPixelX;
        nextY = m_getPixelY;
        m_getPixelQueued = false;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( m_foundation )
    {
        m_foundation->emit_pixelValueUpdated( reqX, reqY, value, valid );
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0, m_foundation, [this, nextX, nextY]() { requestPixelValue( nextX, nextY ); } );
    }
}

void rtimvClientBase::ColorBox_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    bool hasGeometry{ false };
    bool valid{ false };
    int64_t i0{ 0 }, i1{ 0 }, j0{ 0 }, j1{ 0 };
    float min{ 0 }, max{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> asyncLock( m_asyncRpcMutex );

        if( !m_colorBoxPending )
        {
            std::cerr << formatBaseLogMessage( "bug: in ColorBox_callback but colorBoxPending is false" ) << '\n';
            return;
        }

        hasGeometry = m_colorBoxRequestHasGeometry;
        if( hasGeometry )
        {
            i0 = m_colorBoxRequest.upper_left().x();
            i1 = m_colorBoxRequest.lower_right().x();
            j0 = m_colorBoxRequest.upper_left().y();
            j1 = m_colorBoxRequest.lower_right().y();
            valid = status.ok() && m_colorBoxReply.valid();
            if( valid )
            {
                min = m_colorBoxReply.min();
                max = m_colorBoxReply.max();
            }
        }

        contextHolder.reset( m_ColorBoxContext );
        m_ColorBoxContext = nullptr;

        m_colorBoxPending = false;
        queueNext = !std::holds_alternative<std::monostate>( m_queuedColorModeRequest ) && !m_shuttingDown;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( hasGeometry && m_foundation )
    {
        m_foundation->emit_colorBoxUpdated( i0, i1, j0, j1, min, max, valid );
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0,
                            m_foundation,
                            [this]()
                            {
                                sharedLockT connLock( m_connectedMutex );
                                std::lock_guard<std::mutex> asyncLock( m_asyncRpcMutex );
                                if( m_connected && !m_shuttingDown )
                                {
                                    mtxL_dispatchColorModeRequest();
                                }
                            } );
    }
}

void rtimvClientBase::StatsBox_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    bool valid{ false };
    int64_t i0{ 0 }, i1{ 0 }, j0{ 0 }, j1{ 0 };
    float min{ 0 }, max{ 0 }, mean{ 0 }, median{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( !m_statsBoxPending )
        {
            std::cerr << formatBaseLogMessage( "bug: in StatsBox_callback but statsBoxPending is false" ) << '\n';
            return;
        }

        i0 = m_statsBoxInflight_i0;
        i1 = m_statsBoxInflight_i1;
        j0 = m_statsBoxInflight_j0;
        j1 = m_statsBoxInflight_j1;

        if( status.ok() )
        {
            valid = m_statsBoxReply.valid();
            if( valid )
            {
                i0 = m_statsBoxReply.i0();
                i1 = m_statsBoxReply.i1();
                j0 = m_statsBoxReply.j0();
                j1 = m_statsBoxReply.j1();
                min = m_statsBoxReply.min();
                max = m_statsBoxReply.max();
                mean = m_statsBoxReply.mean();
                median = m_statsBoxReply.median();

                m_statsBox = true;
                m_statsBox_i0 = i0;
                m_statsBox_i1 = i1;
                m_statsBox_j0 = j0;
                m_statsBox_j1 = j1;
                m_statsBox_min = min;
                m_statsBox_max = max;
                m_statsBox_mean = mean;
                m_statsBox_median = median;
            }
        }

        contextHolder.reset( m_StatsBoxContext );
        m_StatsBoxContext = nullptr;

        m_statsBoxPending = false;
        queueNext = m_statsBoxQueued && !m_shuttingDown;
        m_statsBoxQueued = false;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( m_foundation )
    {
        m_foundation->emit_statsBoxUpdated( i0, i1, j0, j1, min, max, mean, median, valid );
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0, m_foundation, [this]() { requestStatsBoxValues(); } );
    }
}

void rtimvClientBase::SetColorstretch_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    rtimv::stretch nextStretch{ rtimv::stretch::linear };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( !m_setColorstretchPending )
        {
            std::cerr << formatBaseLogMessage( "bug: in SetColorstretch_callback but setColorstretchPending is false" )
                      << '\n';
            return;
        }

        contextHolder.reset( m_SetColorstretchContext );
        m_SetColorstretchContext = nullptr;

        m_setColorstretchPending = false;
        queueNext = m_setColorstretchQueued && !m_shuttingDown;
        nextStretch = m_setColorstretchDesired;
        m_setColorstretchQueued = false;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0, m_foundation, [this, nextStretch]() { stretch( nextStretch ); } );
    }
}

void rtimvClientBase::SetMinScale_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    float nextValue{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( !m_setMinScalePending )
        {
            std::cerr << formatBaseLogMessage( "bug: in SetMinScale_callback but setMinScalePending is false" ) << '\n';
            return;
        }

        if( status.ok() )
        {
            m_setMinScaleAwaitImage = true;
        }
        else
        {
            queueNext = m_setMinScaleQueued && !m_shuttingDown;
            nextValue = m_setMinScaleDesired;
            m_setMinScaleQueued = false;
        }

        contextHolder.reset( m_SetMinScaleContext );
        m_SetMinScaleContext = nullptr;
        m_setMinScalePending = false;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0, m_foundation, [this, nextValue]() { minScaleData( nextValue ); } );
    }
}

void rtimvClientBase::SetMaxScale_callback( grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder;

    bool queueNext{ false };
    float nextValue{ 0 };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        if( !m_setMaxScalePending )
        {
            std::cerr << formatBaseLogMessage( "bug: in SetMaxScale_callback but setMaxScalePending is false" ) << '\n';
            return;
        }

        if( status.ok() )
        {
            m_setMaxScaleAwaitImage = true;
        }
        else
        {
            queueNext = m_setMaxScaleQueued && !m_shuttingDown;
            nextValue = m_setMaxScaleDesired;
            m_setMaxScaleQueued = false;
        }

        contextHolder.reset( m_SetMaxScaleContext );
        m_SetMaxScaleContext = nullptr;
        m_setMaxScalePending = false;
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        // Requests take the connection lock before the async lock, so report errors after releasing the async lock.
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }

    if( queueNext && m_foundation != nullptr )
    {
        QTimer::singleShot( 0, m_foundation, [this, nextValue]() { maxScaleData( nextValue ); } );
    }
}

void rtimvClientBase::EmptyRpc_callback( grpc::ClientContext *context, grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    std::unique_ptr<grpc::ClientContext> contextHolder( context );

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

        auto it = std::find( m_emptyRpcContexts.begin(), m_emptyRpcContexts.end(), context );
        if( it == m_emptyRpcContexts.end() )
        {
            std::cerr << formatBaseLogMessage( "bug: in EmptyRpc_callback but context is not tracked" ) << '\n';
        }
        else
        {
            m_emptyRpcContexts.erase( it );
        }

        if( m_emptyRpcPending == 0 )
        {
            std::cerr << formatBaseLogMessage( "bug: in EmptyRpc_callback but emptyRpcPending is zero" ) << '\n';
        }
        else
        {
            --m_emptyRpcPending;
        }
    }

    m_asyncRpcCv.notify_all();

    if( !status.ok() )
    {
        sharedLockT connLock( m_connectedMutex );
        REPORT_SERVER_DISCONNECTED
    }
}

bool rtimvClientBase::imageValid()
{
    return true;
}

bool rtimvClientBase::imageValid( size_t n )
{
    return true;
}

double rtimvClientBase::imageTime()
{
    return m_imageTime;
}

double rtimvClientBase::imageTime( size_t n )
{
    if( n == 0 )
    {
        return m_imageTime;
    }

    // get from server?
    return 0;
}

double rtimvClientBase::fpsEst()
{
    return m_fpsEst;
}

double rtimvClientBase::fpsEst( size_t n )
{
    if( n == 0 )
    {
        return m_fpsEst;
    }

    // get from server?
    return 0;
}

double rtimvClientBase::lastCompressionRatio()
{
    return m_lastCompressionRatio;
}

double rtimvClientBase::avgCompressionRatio()
{
    return m_avgCompressionRatio;
}

double rtimvClientBase::avgFrameRate()
{
    return m_avgFrameRate;
}

double rtimvClientBase::lastRttMs()
{
    return m_lastRttMs;
}

double rtimvClientBase::avgRttMs()
{
    return m_avgRttMs;
}

std::string rtimvClientBase::imageName( size_t n )
{
    if( n >= m_imageNames.size() )
    {
        return "";
    }

    return m_imageNames[n];
}

rtimv::imageState rtimvClientBase::imageState() const
{
    auto state = m_imageState;
    if( state.m_cube.m_planeCount == 0 )
    {
        for( size_t i = 0; i < state.m_sources.size() && i < m_imageNames.size(); ++i )
        {
            state.m_sources[i].m_key = m_imageNames[i];
        }
    }

    if( state.m_cube.m_playbackFPS == 0 && state.m_cube.m_planeCount > 1 && m_cubeMode )
    {
        state.m_cube.m_playbackFPS = m_cubeFPS * m_cubeFPSMult;
    }
    return state;
}

void rtimvClientBase::receiveImageState( const remote_rtimv::Image &image )
{
    for( size_t i = 0; i < m_imageState.m_sources.size(); ++i )
    {
        if( i < static_cast<size_t>( image.image_sources_size() ) )
        {
            const auto &source = image.image_sources( static_cast<int>( i ) );
            m_imageState.m_sources[i] = { source.key(), source.fits_path() };
        }
        else
        {
            m_imageState.m_sources[i] = { imageName( i ), {} };
        }
    }

    m_imageState.m_cube = { m_nz, image.no(), image.cube_dir(), image.cube_playback_fps() };
}

uint32_t rtimvClientBase::imageNo( size_t n )
{
    if( n == 0 )
    {
        return m_imageNo;
    }

    SHARED_CONN_LOCK_RET( 0 )

    remote_rtimv::ImageNoRequest request;
    remote_rtimv::ImageNoResponse response;
    grpc::ClientContext context;

    request.set_image( static_cast<uint32_t>( n ) );
    context.set_deadline( std::chrono::system_clock::now() + std::chrono::seconds( 2 ) );

    grpc::Status status = stub_->GetImageNo( &context, request, &response );

    if( status.ok() )
    {
        if( !response.valid() )
        {
            return 0;
        }

        return response.no();
    }
    else
    {
        REPORT_SERVER_DISCONNECTED
        return 0;
    }
}

std::vector<std::string> rtimvClientBase::info( size_t n )
{
    if( n >= m_infoCache.size() )
    {
        return { "" };
    }

    std::vector<std::string> details;
    ageSample age;
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_infoMutex );
        details = m_infoCache[n];
        age = m_ageSamples[n];
    }

    if( details.empty() )
    {
        details.push_back( "" );
    }

    if( age.m_valid )
    {
        const double seconds =
            age.m_seconds + std::chrono::duration<double>( std::chrono::steady_clock::now() - age.m_received ).count();
        if( seconds > 10 )
        {
            const auto position = details.begin() + std::min<size_t>( 2, details.size() );
            const int wholeSeconds =
                static_cast<int>( std::min( seconds, static_cast<double>( std::numeric_limits<int>::max() ) ) );
            details.insert( position, "age: " + std::to_string( wholeSeconds ) + " sec" );
        }
    }

    return details;
}

void rtimvClientBase::pollInfo()
{
    uint64_t connectionGeneration;
    { // mutex scope
        sharedLockT lock( m_connectedMutex );
        if( !m_connected || !stub_ )
        {
            return;
        }
        connectionGeneration = m_connections;
    }

    std::shared_ptr<agesRequestState> agesToSend;
    std::array<std::shared_ptr<infoRequestState>, 4> infoToSend;
    const auto now = std::chrono::steady_clock::now();

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_infoMutex );
        if( m_infoShuttingDown )
        {
            return;
        }

        if( !m_pendingAgesRequest && ( m_lastAgePoll == std::chrono::steady_clock::time_point{} ||
                                       now - m_lastAgePoll >= std::chrono::seconds( 1 ) ) )
        {
            agesToSend = std::make_shared<agesRequestState>();
            agesToSend->m_context = std::make_unique<grpc::ClientContext>();
            agesToSend->m_context->set_deadline( std::chrono::system_clock::now() + std::chrono::seconds( 2 ) );
            agesToSend->m_connectionGeneration = connectionGeneration;
            m_pendingAgesRequest = agesToSend;
            m_lastAgePoll = now;
        }

        for( size_t n = 0; n < infoToSend.size(); ++n )
        {
            if( m_pendingInfoRequests[n] || ( m_lastPathPoll[n] != std::chrono::steady_clock::time_point{} &&
                                              now - m_lastPathPoll[n] < std::chrono::seconds( 60 ) ) )
            {
                continue;
            }

            auto state = std::make_shared<infoRequestState>();
            state->m_context = std::make_unique<grpc::ClientContext>();
            state->m_context->set_deadline( std::chrono::system_clock::now() + std::chrono::seconds( 2 ) );
            state->m_request.set_image( static_cast<uint32_t>( n ) );
            state->m_connectionGeneration = connectionGeneration;
            m_pendingInfoRequests[n] = state;
            infoToSend[n] = std::move( state );
            m_lastPathPoll[n] = now;
        }
    }

    if( agesToSend )
    {
        stub_->async()->GetAges(
            agesToSend->m_context.get(),
            &agesToSend->m_request,
            &agesToSend->m_reply,
            [this, agesToSend]( grpc::Status status )
            {
                beginGrpcCallbackActivity();
                auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );

                bool currentConnection;
                { // mutex scope
                    sharedLockT lock( m_connectedMutex );
                    currentConnection = m_connected && agesToSend->m_connectionGeneration == m_connections;
                }

                { // mutex scope
                    std::lock_guard<std::mutex> lock( m_infoMutex );
                    if( m_pendingAgesRequest == agesToSend )
                    {
                        m_pendingAgesRequest.reset();
                        if( !m_infoShuttingDown && currentConnection && status.ok() )
                        {
                            const auto received = std::chrono::steady_clock::now();
                            for( size_t n = 0; n < m_ageSamples.size(); ++n )
                            {
                                const bool valid = n < static_cast<size_t>( agesToSend->m_reply.ages_size() ) &&
                                                   agesToSend->m_reply.ages( n ).valid();
                                m_ageSamples[n].m_valid = valid;
                                if( valid )
                                {
                                    m_ageSamples[n].m_seconds = agesToSend->m_reply.ages( n ).seconds();
                                    m_ageSamples[n].m_received = received;
                                }
                                else
                                {
                                    m_infoCache[n].clear();
                                }
                            }
                        }
                    }
                }
                m_infoCv.notify_all();
            } );
    }

    for( size_t n = 0; n < infoToSend.size(); ++n )
    {
        auto state = infoToSend[n];
        if( !state )
        {
            continue;
        }

        stub_->async()->GetInfo(
            state->m_context.get(),
            &state->m_request,
            &state->m_reply,
            [this, state, n]( grpc::Status status )
            {
                beginGrpcCallbackActivity();
                auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );

                bool currentConnection;
                { // mutex scope
                    sharedLockT lock( m_connectedMutex );
                    currentConnection = m_connected && state->m_connectionGeneration == m_connections;
                }

                { // mutex scope
                    std::lock_guard<std::mutex> lock( m_infoMutex );
                    if( m_pendingInfoRequests[n] == state )
                    {
                        m_pendingInfoRequests[n].reset();
                        if( !m_infoShuttingDown && currentConnection && status.ok() )
                        {
                            auto &details = m_infoCache[n];
                            details.clear();
                            if( state->m_reply.valid() )
                            {
                                for( const auto &line : state->m_reply.info() )
                                {
                                    if( line.rfind( "age: ", 0 ) != 0 )
                                    {
                                        details.push_back( line );
                                    }
                                }
                            }
                        }
                    }
                }
                m_infoCv.notify_all();
            } );
    }
}

void rtimvClientBase::mtxL_setImsize( uint32_t x, uint32_t y, uint32_t z, const uniqueLockT &lock )
{

    m_nz = z;
    m_foundation->emit_nzUpdated( m_nz );

    if( m_nx != x || m_ny != y )
    {
        m_nx = x;
        m_ny = y;

        mtxL_postSetImsize( lock );
    }
}

uint32_t rtimvClientBase::nx()
{
    return m_nx;
}

uint32_t rtimvClientBase::ny()
{
    return m_ny;
}

uint32_t rtimvClientBase::nz()
{
    return m_nz;
}

void rtimvClientBase::cubeMode( bool cm )
{
    m_cubeMode = cm;

    setCurrImageTimeout();

    m_foundation->emit_cubeModeUpdated( m_cubeMode );
}

void rtimvClientBase::cubeFPS( float fps )
{
    if( fps < 0 )
    {
        fps = 0;
    }
    m_desiredCubeFPS = fps;
    setCurrImageTimeout();

    m_foundation->emit_cubeFPSUpdated( m_cubeFPS, m_desiredCubeFPS );
}

void rtimvClientBase::cubeFPSMult( float mult )
{
    m_cubeFPSMult = mult;
    setCurrImageTimeout();
    m_foundation->emit_cubeFPSMultUpdated( m_cubeFPSMult );
}

void rtimvClientBase::cubeDir( int dir )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::CubeDirRequest>();
    auto response = std::make_shared<remote_rtimv::CubeDirResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_dir( dir );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->CubeDir( context,
                             request.get(),
                             response.get(),
                             [this, context, request, response]( grpc::Status status )
                             { this->EmptyRpc_callback( context, status ); } );
}

void rtimvClientBase::cubeFrame( uint32_t fno )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::CubeFrameRequest>();
    auto response = std::make_shared<remote_rtimv::CubeFrameResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_frame( fno );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->CubeFrame( context,
                               request.get(),
                               response.get(),
                               [this, context, request, response]( grpc::Status status )
                               { this->EmptyRpc_callback( context, status ); } );
}

void rtimvClientBase::cubeFrameDelta( int32_t dfno )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::CubeFrameDeltaRequest>();
    auto response = std::make_shared<remote_rtimv::CubeFrameDeltaResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_delta( dfno );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->CubeFrameDelta( context,
                                    request.get(),
                                    response.get(),
                                    [this, context, request, response]( grpc::Status status )
                                    { this->EmptyRpc_callback( context, status ); } );
}

void rtimvClientBase::updateCube()
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::UpdateCubeRequest>();
    auto response = std::make_shared<remote_rtimv::UpdateCubeResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->UpdateCube( context,
                                request.get(),
                                response.get(),
                                [this, context, request, response]( grpc::Status status )
                                { this->EmptyRpc_callback( context, status ); } );
}

void rtimvClientBase::updateCubeFrame()
{
    m_foundation->emit_cubeFrameUpdated( imageNo( 0 ) );
}

void rtimvClientBase::setCurrImageTimeout()
{
    int cubeTimeout;
    int currImageTimeout;

    if( m_desiredCubeFPS <= 0 || m_nz <= 1 )
    {
        m_foundation->m_cubeTimer.stop();

        if( m_nz <= 1 )
        {
            m_foundation->m_cubeFrameUpdateTimer.stop();
        }
        else
        {
            m_foundation->m_cubeFrameUpdateTimer.start( 250 );
        }

        m_cubeFPS = 0;

        m_foundation->emit_cubeFPSUpdated( m_cubeFPS, m_desiredCubeFPS );

        currImageTimeout = m_imageTimeout;
    }
    else // it's a cube, cube mode is on, and FPS > 0
    {
        // First get our wish
        cubeTimeout = std::round( 1000. / ( m_desiredCubeFPS * m_cubeFPSMult ) );

        if( cubeTimeout < 1 )
        {
            cubeTimeout = 1;
        }

        if( cubeTimeout <= m_imageTimeout )
        {
            // Report reality
            m_cubeFPS = ( 1000.0 / cubeTimeout ) / m_cubeFPSMult;
            currImageTimeout = cubeTimeout;
        }
        else
        {
            // Now get reality with imageTimeout
            int f = std::round( ( 1.0 * cubeTimeout ) / m_imageTimeout );
            if( f <= 0 )
            {
                f = 1;
            }

            // Report reality
            m_cubeFPS = ( 1000.0 / ( f * m_imageTimeout ) ) / m_cubeFPSMult;

            // Implement reality
            cubeTimeout = std::round( 1000. / ( m_cubeFPS * m_cubeFPSMult ) );
            currImageTimeout = m_imageTimeout;
        }

        if( m_cubeMode )
        {
            m_foundation->m_cubeTimer.start( cubeTimeout );
            m_foundation->m_cubeFrameUpdateTimer.start( 250 );
        }
        else
        {
            m_cubeFPS = 0;
            m_foundation->m_cubeTimer.stop();
        }

        m_foundation->emit_cubeFPSUpdated( m_cubeFPS, m_desiredCubeFPS );
    }

    m_currImageTimeout = currImageTimeout;
}

void rtimvClientBase::updateRollingRttStats( double rttMs )
{
    if( m_rollingStatsFrames < 1 )
    {
        m_rollingStatsFrames = 1;
    }

    m_lastRttMs = rttMs;

    m_recentRtts.push_back( rttMs );
    m_rttRollingSum += rttMs;

    while( static_cast<int>( m_recentRtts.size() ) > m_rollingStatsFrames )
    {
        m_rttRollingSum -= m_recentRtts.front();
        m_recentRtts.pop_front();
    }

    if( !m_recentRtts.empty() )
    {
        m_avgRttMs = m_rttRollingSum / static_cast<double>( m_recentRtts.size() );
    }
}

void rtimvClientBase::updateRollingTransportStats(
    uint32_t nx, uint32_t ny, size_t compressedBytes, uint32_t sourceBytesPerPixel, bool validPayload )
{
    if( m_rollingStatsFrames < 1 )
    {
        m_rollingStatsFrames = 1;
    }

    const auto now = std::chrono::steady_clock::now();
    if( m_lastArrivalTime != std::chrono::steady_clock::time_point{} )
    {
        const std::chrono::duration<double> dt = now - m_lastArrivalTime;
        const double seconds = dt.count();
        if( seconds > 0 )
        {
            m_recentFrameIntervals.push_back( seconds );
            m_fpsRollingSum += seconds;

            while( static_cast<int>( m_recentFrameIntervals.size() ) > m_rollingStatsFrames )
            {
                m_fpsRollingSum -= m_recentFrameIntervals.front();
                m_recentFrameIntervals.pop_front();
            }

            if( !m_recentFrameIntervals.empty() )
            {
                const double avgFrameInterval = m_fpsRollingSum / static_cast<double>( m_recentFrameIntervals.size() );
                if( avgFrameInterval > 0 )
                {
                    const double computedAvgFrameRate = 1.0 / avgFrameInterval;
                    if( m_lastFrameRatePublishTime == std::chrono::steady_clock::time_point{} ||
                        now - m_lastFrameRatePublishTime >= avgFrameRatePublishInterval )
                    {
                        m_avgFrameRate = computedAvgFrameRate;
                        m_lastFrameRatePublishTime = now;
                    }
                }
            }
        }
    }
    m_lastArrivalTime = now;

    if( !validPayload || compressedBytes == 0 || sourceBytesPerPixel == 0 )
    {
        return;
    }

    const double sourceBytes =
        static_cast<double>( nx ) * static_cast<double>( ny ) * static_cast<double>( sourceBytesPerPixel );
    if( sourceBytes <= 0 )
    {
        return;
    }

    const double compressionRatio = sourceBytes / static_cast<double>( compressedBytes );
    m_lastCompressionRatio = compressionRatio;

    m_recentCompressionRatios.push_back( compressionRatio );
    m_compressionRollingSum += compressionRatio;

    while( static_cast<int>( m_recentCompressionRatios.size() ) > m_rollingStatsFrames )
    {
        m_compressionRollingSum -= m_recentCompressionRatios.front();
        m_recentCompressionRatios.pop_front();
    }

    if( !m_recentCompressionRatios.empty() )
    {
        m_avgCompressionRatio = m_compressionRollingSum / static_cast<double>( m_recentCompressionRatios.size() );
    }
}

void rtimvClientBase::imageTimeout( int to )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ImageTimeoutRequest>();
    auto response = std::make_shared<remote_rtimv::ImageTimeoutResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_timeout( to );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetImageTimeout( context,
                                     request.get(),
                                     response.get(),
                                     [this, context, request, response]( grpc::Status status )
                                     { this->EmptyRpc_callback( context, status ); } );
}

int rtimvClientBase::imageTimeout()
{
    return m_imageTimeout;
}

void rtimvClientBase::imageRequestWindow( int window )
{
    const size_t clampedWindow =
        static_cast<size_t>( std::clamp( window, minImageRequestWindow, maxImageRequestWindow ) );
    bool requestMoreImages{ false };

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageRequestMutex );

        requestMoreImages = !m_shuttingDown && clampedWindow > m_targetImageWindow;
        m_targetImageWindow = clampedWindow;
    }

    if( requestMoreImages && m_foundation != nullptr )
    {
        m_foundation->emit_ImageNeeded();
    }
}

int rtimvClientBase::imageRequestWindow()
{
    std::lock_guard<std::mutex> lock( m_imageRequestMutex );
    return static_cast<int>( m_targetImageWindow );
}

int rtimvClientBase::currImageTimeout()
{
    return m_currImageTimeout;
}

void rtimvClientBase::quality( int q )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::QualityRequest>();
    auto response = std::make_shared<remote_rtimv::QualityResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_quality( q );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetQuality( context,
                                request.get(),
                                response.get(),
                                [this, context, request, response]( grpc::Status status )
                                { this->EmptyRpc_callback( context, status ); } );
}

int rtimvClientBase::quality()
{
    return m_quality;
}

void rtimvClientBase::subtractDark( bool sd )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::SubDarkRequest>();
    auto response = std::make_shared<remote_rtimv::SubDarkResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_subtract_dark( sd );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetSubDark( context,
                                request.get(),
                                response.get(),
                                [this, context, request, response]( grpc::Status status )
                                { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::subtractDark()
{
    return m_subtractDark;
}

void rtimvClientBase::applyMask( bool amsk )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ApplyMaskRequest>();
    auto response = std::make_shared<remote_rtimv::ApplyMaskResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_apply_mask( amsk );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetApplyMask( context,
                                  request.get(),
                                  response.get(),
                                  [this, context, request, response]( grpc::Status status )
                                  { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::applyMask()
{
    return m_applyMask;
}

void rtimvClientBase::applySatMask( bool asmsk )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ApplySatMaskRequest>();
    auto response = std::make_shared<remote_rtimv::ApplySatMaskResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_apply_sat_mask( asmsk );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetApplySatMask( context,
                                     request.get(),
                                     response.get(),
                                     [this, context, request, response]( grpc::Status status )
                                     { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::applySatMask()
{
    return m_applySatMask;
}

void rtimvClientBase::hpFilter( rtimv::hpFilter filter )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::HPFilterRequest>();
    auto response = std::make_shared<remote_rtimv::HPFilterResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_hp_filter( rtimv::hpFilter2grpc( filter ) );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetHPFilter( context,
                                 request.get(),
                                 response.get(),
                                 [this, context, request, response]( grpc::Status status )
                                 { this->EmptyRpc_callback( context, status ); } );
}

rtimv::hpFilter rtimvClientBase::hpFilter()
{
    return m_hpFilter;
}

void rtimvClientBase::hpfFW( float fw )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::FilterWidthRequest>();
    auto response = std::make_shared<remote_rtimv::FilterWidthResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_width( fw );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetHPFW( context,
                             request.get(),
                             response.get(),
                             [this, context, request, response]( grpc::Status status )
                             { this->EmptyRpc_callback( context, status ); } );
}

float rtimvClientBase::hpfFW()
{
    return m_hpfFW;
}

void rtimvClientBase::applyHPFilter( bool apply )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ApplyFilterRequest>();
    auto response = std::make_shared<remote_rtimv::ApplyFilterResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_apply_filter( apply );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetApplyHPFilter( context,
                                      request.get(),
                                      response.get(),
                                      [this, context, request, response]( grpc::Status status )
                                      { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::applyHPFilter()
{
    return m_applyHPFilter;
}

void rtimvClientBase::lpFilter( rtimv::lpFilter filter )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::LPFilterRequest>();
    auto response = std::make_shared<remote_rtimv::LPFilterResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_lp_filter( rtimv::lpFilter2grpc( filter ) );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetLPFilter( context,
                                 request.get(),
                                 response.get(),
                                 [this, context, request, response]( grpc::Status status )
                                 { this->EmptyRpc_callback( context, status ); } );
}

rtimv::lpFilter rtimvClientBase::lpFilter()
{
    return m_lpFilter;
}

void rtimvClientBase::lpfFW( float fw )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::FilterWidthRequest>();
    auto response = std::make_shared<remote_rtimv::FilterWidthResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_width( fw );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetLPFW( context,
                             request.get(),
                             response.get(),
                             [this, context, request, response]( grpc::Status status )
                             { this->EmptyRpc_callback( context, status ); } );
}

float rtimvClientBase::lpfFW()
{
    return m_lpfFW;
}

void rtimvClientBase::applyLPFilter( bool apply )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ApplyFilterRequest>();
    auto response = std::make_shared<remote_rtimv::ApplyFilterResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_apply_filter( apply );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetApplyLPFilter( context,
                                      request.get(),
                                      response.get(),
                                      [this, context, request, response]( grpc::Status status )
                                      { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::applyLPFilter()
{
    return m_applyLPFilter;
}

void rtimvClientBase::applyMTF( bool apply )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ApplyMTFRequest>();
    auto response = std::make_shared<remote_rtimv::ApplyMTFResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_apply_mtf( apply );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetApplyMTF( context,
                                 request.get(),
                                 response.get(),
                                 [this, context, request, response]( grpc::Status status )
                                 { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::applyMTF()
{
    return m_applyMTF;
}

float rtimvClientBase::calPixel( uint32_t x, uint32_t y )
{
    requestPixelValue( x, y );
    return 0;
}

void rtimvClientBase::mtxL_load_colorbarImpl( rtimv::colorbar cb, bool update )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::ColorbarRequest>();
    auto response = std::make_shared<remote_rtimv::ColorbarResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_colorbar( rtimv::colorbar2grpc( cb ) );
    request->set_update( update );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetColorbar( context,
                                 request.get(),
                                 response.get(),
                                 [this, context, request, response]( grpc::Status status )
                                 { this->EmptyRpc_callback( context, status ); } );
}

void rtimvClientBase::mtxL_load_colorbar( rtimv::colorbar cb, bool update, const uniqueLockT &lock )
{
    assert( lock.owns_lock() );

    mtxL_load_colorbarImpl( cb, update );
}

void rtimvClientBase::mtxL_load_colorbar( rtimv::colorbar cb, bool update, const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    mtxL_load_colorbarImpl( cb, update );
}

void rtimvClientBase::mtxUL_load_colorbar( rtimv::colorbar cb, bool update )
{
    sharedLockT lock( m_calMutex );

    mtxL_load_colorbar( cb, update, lock );
}

rtimv::colorbar rtimvClientBase::colorbar()
{
    return m_colorbar;
}

void rtimvClientBase::mtxUL_colormode( rtimv::colormode m )
{
    sharedLockT lock( m_calMutex );

    mtxL_colormode( m, lock );
}

void rtimvClientBase::mtxL_colormode( rtimv::colormode m, const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    if( m == rtimv::colormode::minmaxbox )
    {
        requestColorBoxValues();
    }
    else
    {
        SHARED_CONN_LOCK

        std::lock_guard<std::mutex> asyncLock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            return;
        }

        // An older box RPC must finish before switching away from box mode.
        m_queuedColorModeRequest = m;
        mtxL_dispatchColorModeRequest();
    }

    m_colormode = m;

    mtxL_postColormode( m, lock );
}

rtimv::colormode rtimvClientBase::colormode()
{
    return m_colormode;
}

void rtimvClientBase::colorBox_i0( int64_t i0 )
{
    m_colorBox_i0 = i0;
}

int64_t rtimvClientBase::colorBox_i0()
{
    return m_colorBox_i0;
}

void rtimvClientBase::colorBox_i1( int64_t i1 )
{
    m_colorBox_i1 = i1;
}

int64_t rtimvClientBase::colorBox_i1()
{
    return m_colorBox_i1;
}

void rtimvClientBase::colorBox_j0( int64_t j0 )
{
    m_colorBox_j0 = j0;
}

int64_t rtimvClientBase::colorBox_j0()
{
    return m_colorBox_j0;
}

void rtimvClientBase::colorBox_j1( int64_t j1 )
{
    m_colorBox_j1 = j1;
}

int64_t rtimvClientBase::colorBox_j1()
{
    return m_colorBox_j1;
}

float rtimvClientBase::colorBox_min()
{
    return m_colorBox_min;
}

float rtimvClientBase::colorBox_max()
{
    return m_colorBox_max;
}

void rtimvClientBase::statsBox( bool sb )
{
    m_statsBox = sb;

    if( sb )
    {
        return;
    }

    m_statsBox_min = 0;
    m_statsBox_max = 0;
    m_statsBox_mean = 0;
    m_statsBox_median = 0;
    m_statsBox_i0 = 1;
    m_statsBox_j0 = 1;
    m_statsBox_i1 = 0;
    m_statsBox_j1 = 0;

    requestStatsBoxValues();
}

bool rtimvClientBase::statsBox()
{
    return m_statsBox;
}

void rtimvClientBase::statsBox_i0( int64_t i0 )
{
    m_statsBox_i0 = i0;
}

int64_t rtimvClientBase::statsBox_i0()
{
    return m_statsBox_i0;
}

void rtimvClientBase::statsBox_i1( int64_t i1 )
{
    m_statsBox_i1 = i1;
}

int64_t rtimvClientBase::statsBox_i1()
{
    return m_statsBox_i1;
}

void rtimvClientBase::statsBox_j0( int64_t j0 )
{
    m_statsBox_j0 = j0;
}

int64_t rtimvClientBase::statsBox_j0()
{
    return m_statsBox_j0;
}

void rtimvClientBase::statsBox_j1( int64_t j1 )
{
    m_statsBox_j1 = j1;
}

int64_t rtimvClientBase::statsBox_j1()
{
    return m_statsBox_j1;
}

float rtimvClientBase::statsBox_min()
{
    return m_statsBox_min;
}

float rtimvClientBase::statsBox_max()
{
    return m_statsBox_max;
}

float rtimvClientBase::statsBox_mean()
{
    return m_statsBox_mean;
}

float rtimvClientBase::statsBox_median()
{
    return m_statsBox_median;
}

void rtimvClientBase::mtxUL_calcStatsBox()
{
    requestStatsBoxValues();
}

void rtimvClientBase::mtxUL_globalStats( bool enabled, bool useMask )
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        mtxL_globalStats( enabled, useMask );
    }
    dispatchGlobalStats();
    m_foundation->emit_globalStatsUpdated();
}

void rtimvClientBase::mtxL_globalStats( bool enabled, bool useMask )
{
    m_globalStatsHaveIntent = true;
    m_globalStatsDesired = enabled;
    m_globalStatsHaveMaskIntent = true;
    m_globalStatsMaskDesired = useMask;
}

rtimv::globalStatsState rtimvClientBase::globalStats()
{
    sharedLockT connLock( m_connectedMutex );
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    auto result = m_globalStats;
    if( !m_connected )
    {
        result = {};
        result.m_enabled = m_globalStats.m_enabled;
        result.m_useMask = m_globalStats.m_useMask;
        result.m_status = rtimv::globalStatsStatus::noImage;
    }
    return result;
}

bool rtimvClientBase::globalStatsRequested()
{
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    return m_globalStatsHaveIntent ? m_globalStatsDesired : m_globalStats.m_enabled;
}

bool rtimvClientBase::globalStatsUseMaskRequested()
{
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    return m_globalStatsHaveMaskIntent ? m_globalStatsMaskDesired : m_globalStats.m_useMask;
}

bool rtimvClientBase::globalStatsPending()
{
    sharedLockT connLock( m_connectedMutex );
    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
    return m_connected && m_globalStatsSupported &&
           ( m_pendingGlobalStats || ( m_globalStatsHaveIntent && m_globalStatsDesired != m_globalStats.m_enabled ) ||
             ( m_globalStatsHaveMaskIntent && m_globalStatsMaskDesired != m_globalStats.m_useMask ) );
}

void rtimvClientBase::dispatchGlobalStats()
{
    sharedLockT connLock( m_connectedMutex );
    std::shared_ptr<globalStatsRequestState> state;
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        const bool enabled = m_globalStatsHaveIntent ? m_globalStatsDesired : m_globalStats.m_enabled;
        const bool useMask = m_globalStatsHaveMaskIntent ? m_globalStatsMaskDesired : m_globalStats.m_useMask;
        if( m_shuttingDown || !m_connected || !stub_ || !m_globalStatsSupported ||
            !( m_globalStatsHaveIntent || m_globalStatsHaveMaskIntent ) || m_pendingGlobalStats ||
            ( m_globalStatsSent && m_globalStatsLastSent == enabled && m_globalStatsLastMaskSent == useMask ) )
        {
            return;
        }
        state = std::make_shared<globalStatsRequestState>();
        state->m_generation = m_connections;
        state->m_request.set_enabled( enabled );
        state->m_request.set_use_mask( useMask );
        state->m_context.set_deadline( std::chrono::system_clock::now() + std::chrono::seconds( 2 ) );
        m_pendingGlobalStats = state;
        m_globalStatsRpcPending = true;
        m_globalStatsSent = true;
        m_globalStatsLastSent = enabled;
        m_globalStatsLastMaskSent = useMask;
    }

    stub_->async()->SetGlobalStats( &state->m_context,
                                    &state->m_request,
                                    &state->m_reply,
                                    [this, state]( grpc::Status status ) { globalStats_callback( state, status ); } );
}

void rtimvClientBase::globalStats_callback( std::shared_ptr<globalStatsRequestState> state, grpc::Status status )
{
    beginGrpcCallbackActivity();
    auto callbackGuard = std::shared_ptr<void>( nullptr, [this]( void * ) { endGrpcCallbackActivity(); } );
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        state->m_status = status;
        m_globalStatsRpcPending = false;
    }
    m_asyncRpcCv.notify_all();
    if( !m_shuttingDown )
    {
        QMetaObject::invokeMethod( m_foundation, "GlobalStatsReceived", Qt::QueuedConnection );
    }
}

void rtimvClientBase::GlobalStatsReceived()
{
    std::string error;
    { // mutex scope
        uniqueLockT connLock( m_connectedMutex );
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown || m_globalStatsRpcPending || !m_pendingGlobalStats )
        {
            return;
        }
        auto state = std::move( m_pendingGlobalStats );
        if( state->m_generation == m_connections && !state->m_status.ok() )
        {
            m_globalStats = {};
            if( state->m_status.error_code() == grpc::StatusCode::UNIMPLEMENTED )
            {
                m_globalStatsSupported = false;
                m_globalStatsRpcUnsupported = true;
                m_globalStats.m_status = rtimv::globalStatsStatus::unsupported;
            }
            else
            {
                m_connected = false;
                m_globalStatsSent = false;
                m_globalStats.m_status = rtimv::globalStatsStatus::noImage;
                error = state->m_status.error_message();
            }
        }
    }

    if( !error.empty() )
    {
        std::cerr << formatBaseLogMessage( "SetGlobalStats: " + error ) << '\n';
    }
    dispatchGlobalStats();
    m_foundation->emit_globalStatsUpdated();
}

void rtimvClientBase::GlobalStatsUnavailable( qulonglong generation )
{
    { // mutex scope
        sharedLockT connLock( m_connectedMutex );
        if( m_shuttingDown || generation != m_connections )
        {
            return;
        }
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        const bool enabled = m_globalStats.m_enabled;
        const bool useMask = m_globalStats.m_useMask;
        m_globalStats = {};
        m_globalStats.m_enabled = enabled;
        m_globalStats.m_useMask = useMask;
        m_globalStats.m_status = rtimv::globalStatsStatus::noImage;
    }
    m_foundation->emit_globalStatsUpdated();
}

void rtimvClientBase::receiveGlobalStats( const remote_rtimv::Image &reply )
{
    rtimv::globalStatsState result;
    if( reply.has_global_stats() )
    {
        const auto &stats = reply.global_stats();
        result.m_enabled = stats.enabled();
        result.m_useMask = stats.use_mask();
        switch( stats.status() )
        {
        case remote_rtimv::GLOBAL_STATS_VALID:
            result.m_status = rtimv::globalStatsStatus::valid;
            break;
        case remote_rtimv::GLOBAL_STATS_NO_IMAGE:
            result.m_status = rtimv::globalStatsStatus::noImage;
            break;
        case remote_rtimv::GLOBAL_STATS_NO_MASK:
            result.m_status = rtimv::globalStatsStatus::noMask;
            break;
        case remote_rtimv::GLOBAL_STATS_SIZE_MISMATCH:
            result.m_status = rtimv::globalStatsStatus::sizeMismatch;
            break;
        case remote_rtimv::GLOBAL_STATS_EMPTY:
            result.m_status = rtimv::globalStatsStatus::empty;
            break;
        case remote_rtimv::GLOBAL_STATS_UNSUPPORTED:
            result.m_status = rtimv::globalStatsStatus::unsupported;
            break;
        default:
            result.m_status = rtimv::globalStatsStatus::unavailable;
            break;
        }
        if( result.m_enabled && result.m_status == rtimv::globalStatsStatus::valid && stats.count() > 0 &&
            std::isfinite( stats.min() ) && std::isfinite( stats.max() ) && std::isfinite( stats.mean() ) &&
            std::isfinite( stats.median() ) )
        {
            result.m_count = stats.count();
            result.m_min = stats.min();
            result.m_max = stats.max();
            result.m_mean = stats.mean();
            result.m_median = stats.median();
        }
        else if( result.m_status == rtimv::globalStatsStatus::valid )
        {
            result.m_status = rtimv::globalStatsStatus::unavailable;
        }
    }
    else
    {
        result.m_status = rtimv::globalStatsStatus::unsupported;
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        m_globalStatsSupported = reply.has_global_stats() && !m_globalStatsRpcUnsupported;
        if( m_globalStatsRpcUnsupported )
        {
            result = {};
            result.m_status = rtimv::globalStatsStatus::unsupported;
        }
        m_globalStats = result;
    }
    dispatchGlobalStats();
    m_foundation->emit_globalStatsUpdated();
}

void rtimvClientBase::stretch( rtimv::stretch cs )
{
    SHARED_CONN_LOCK

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    m_setColorstretchDesired = cs;

    if( m_setColorstretchPending )
    {
        m_setColorstretchQueued = true;
        return;
    }

    if( m_SetColorstretchContext )
    {
        std::cerr << formatBaseLogMessage( std::format(
                         "bug: in stretch but SetColorstretchContext is allocated {} {}", __FILE__, __LINE__ ) )
                  << '\n';
        return;
    }

    m_setColorstretchRequest.set_colorstretch( rtimv::stretch2grpc( m_setColorstretchDesired ) );

    m_SetColorstretchContext = new grpc::ClientContext;
    m_SetColorstretchContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );

    m_setColorstretchPending = true;

    stub_->async()->SetColorstretch( m_SetColorstretchContext,
                                     &m_setColorstretchRequest,
                                     &m_setColorstretchReply,
                                     [this]( grpc::Status status ) { this->SetColorstretch_callback( status ); } );
}

rtimv::stretch rtimvClientBase::stretch()
{
    return m_stretch;
}

void rtimvClientBase::minScaleData( float md )
{
    SHARED_CONN_LOCK

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    m_setMinScaleDesired = md;
    m_minScaleData = md;

    if( m_setMinScalePending || m_setMinScaleAwaitImage )
    {
        m_setMinScaleQueued = true;
        return;
    }

    if( m_SetMinScaleContext )
    {
        std::cerr << formatBaseLogMessage( std::format(
                         "bug: in minScaleData but SetMinScaleContext is allocated {} {}", __FILE__, __LINE__ ) )
                  << '\n';
        return;
    }

    m_setMinScaleRequest.set_value( m_setMinScaleDesired );
    m_setMinScaleInflight = m_setMinScaleDesired;
    m_setMinScalePrevAtSend = m_minScaleData;

    m_SetMinScaleContext = new grpc::ClientContext;
    m_SetMinScaleContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );

    m_setMinScalePending = true;

    stub_->async()->SetMinScale( m_SetMinScaleContext,
                                 &m_setMinScaleRequest,
                                 &m_setMinScaleReply,
                                 [this]( grpc::Status status ) { this->SetMinScale_callback( status ); } );
}

float rtimvClientBase::minScaleData()
{
    return m_minScaleData;
}

void rtimvClientBase::maxScaleData( float md )
{
    SHARED_CONN_LOCK

    std::lock_guard<std::mutex> lock( m_asyncRpcMutex );

    if( m_shuttingDown )
    {
        return;
    }

    m_setMaxScaleDesired = md;
    m_maxScaleData = md;

    if( m_setMaxScalePending || m_setMaxScaleAwaitImage )
    {
        m_setMaxScaleQueued = true;
        return;
    }

    if( m_SetMaxScaleContext )
    {
        std::cerr << formatBaseLogMessage( std::format(
                         "bug: in maxScaleData but SetMaxScaleContext is allocated {} {}", __FILE__, __LINE__ ) )
                  << '\n';
        return;
    }

    m_setMaxScaleRequest.set_value( m_setMaxScaleDesired );
    m_setMaxScaleInflight = m_setMaxScaleDesired;
    m_setMaxScalePrevAtSend = m_maxScaleData;

    m_SetMaxScaleContext = new grpc::ClientContext;
    m_SetMaxScaleContext->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );

    m_setMaxScalePending = true;

    stub_->async()->SetMaxScale( m_SetMaxScaleContext,
                                 &m_setMaxScaleRequest,
                                 &m_setMaxScaleReply,
                                 [this]( grpc::Status status ) { this->SetMaxScale_callback( status ); } );
}

float rtimvClientBase::maxScaleData()
{
    return m_maxScaleData;
}

void rtimvClientBase::bias( float b )
{
    float cont = contrast();

    minScaleData( b - 0.5 * cont );
    maxScaleData( b + 0.5 * cont );
}

float rtimvClientBase::bias()
{
    return 0.5 * ( m_maxScaleData + m_minScaleData );
}

void rtimvClientBase::bias_rel( float br )
{
    float cont = contrast();

    minScaleData( m_minImageData + br * ( m_maxImageData - m_minImageData ) - 0.5 * cont );
    maxScaleData( m_minImageData + br * ( m_maxImageData - m_minImageData ) + 0.5 * cont );
}

float rtimvClientBase::bias_rel()
{
    return 0.5 * ( m_maxScaleData + m_minScaleData ) / ( m_maxScaleData - m_minScaleData );
}

void rtimvClientBase::contrast( float c )
{
    float b = bias();
    minScaleData( b - 0.5 * c );
    maxScaleData( b + 0.5 * c );
}

float rtimvClientBase::contrast()
{
    return m_maxScaleData - m_minScaleData;
}

float rtimvClientBase::contrast_rel()
{
    return ( m_maxImageData - m_minImageData ) / ( m_maxScaleData - m_minScaleData );
}

void rtimvClientBase::contrast_rel( float cr )
{
    float b = bias();
    minScaleData( b - .5 * ( m_maxImageData - m_minImageData ) / cr );
    maxScaleData( b + .5 * ( m_maxImageData - m_minImageData ) / cr );
}

void rtimvClientBase::mtxUL_autoScale( bool as )
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::AutoscaleRequest>();
    auto response = std::make_shared<remote_rtimv::AutoscaleResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    request->set_autoscale( as );

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->SetAutoscale( context,
                                  request.get(),
                                  response.get(),
                                  [this, context, request, response]( grpc::Status status )
                                  { this->EmptyRpc_callback( context, status ); } );
}

bool rtimvClientBase::autoScale()
{
    return m_autoScale;
}

void rtimvClientBase::mtxUL_reStretch()
{
    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::RestretchRequest>();
    auto response = std::make_shared<remote_rtimv::RestretchResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->Restretch( context,
                               request.get(),
                               response.get(),
                               [this, context, request, response]( grpc::Status status )
                               { this->EmptyRpc_callback( context, status ); } );
}

uint8_t rtimvClientBase::lightness( int x, int y )
{
    if( !m_qim )
    {
        return 0;
    }

    return m_qim->pixelColor( x, y ).lightness();
}

void rtimvClientBase::mtxUL_recolor()
{
    sharedLockT lock( m_calMutex );
    mtxL_recolor( lock );
}

void rtimvClientBase::mtxL_recolor( const sharedLockT &lock )
{
    static_cast<void>( lock );

    SHARED_CONN_LOCK

    auto request = std::make_shared<remote_rtimv::RecolorRequest>();
    auto response = std::make_shared<remote_rtimv::RecolorResponse>();
    auto *context = new grpc::ClientContext;

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_asyncRpcMutex );
        if( m_shuttingDown )
        {
            delete context;
            return;
        }
        m_emptyRpcContexts.push_back( context );
        ++m_emptyRpcPending;
    }

    context->set_deadline( std::chrono::system_clock::now() + std::chrono::milliseconds( 2000 ) );
    stub_->async()->Recolor( context,
                             request.get(),
                             response.get(),
                             [this, context, request, response]( grpc::Status status )
                             { this->EmptyRpc_callback( context, status ); } );
}

uint32_t rtimvClientBase::saturated()
{
    return m_saturated;
}

float rtimvClientBase::minImageData()
{
    return m_minImageData;
}

float rtimvClientBase::maxImageData()
{
    return m_maxImageData;
}

float rtimvClientBase::zoomLevel()
{
    return m_zoomLevel;
}

float rtimvClientBase::zoomLevelMin()
{
    return m_zoomLevelMin;
}

float rtimvClientBase::zoomLevelMax()
{
    return m_zoomLevelMax;
}

void rtimvClientBase::zoomLevel( float zl )
{
    if( zl < m_zoomLevelMin )
    {
        zl = m_zoomLevelMin;
    }

    if( zl > m_zoomLevelMax )
    {
        zl = m_zoomLevelMax;
    }

    m_zoomLevel = zl;

    RTIMV_DEBUG_BREADCRUMB

    post_zoomLevel();

    RTIMV_DEBUG_BREADCRUMB
}

bool rtimvClientBase::realTimeStopped()
{
    // get from server
    return false;
}

void rtimvClientBase::realTimeStopped( bool rts )
{
    // send to server
}

void rtimvClientBase::updateFPS()
{
    return;
}

void rtimvClientBase::updateAge()
{
    return;
}

void rtimvClientBase::updateNC()
{
    return;
}
