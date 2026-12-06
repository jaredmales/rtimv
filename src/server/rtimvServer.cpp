/** \file rtimvServer.cpp
 * \brief Definitions for the rtimvServer class
 *
 *
 */

#include "rtimvServer.hpp"
#include "rtimvLog.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace
{
std::string image0OrUnknown( rtimvServerThread *imageTh )
{
    if( imageTh == nullptr )
    {
        return "unknown";
    }

    std::string im0 = imageTh->imageState().m_sources[0].m_key;
    if( im0.empty() )
    {
        return "unknown";
    }

    return im0;
}

std::string boolString( bool value )
{
    if( value )
    {
        return "true";
    }

    return "false";
}

std::string quotedOrUnset( const std::string &value )
{
    if( value.empty() )
    {
        return "<unset>";
    }

    return "'" + value + "'";
}

void appendUniqueConfigSources( std::vector<std::string> &loadedFiles, const std::vector<std::string> &sources )
{
    for( const auto &source : sources )
    {
        if( source.empty() || source == "command line" )
        {
            continue;
        }

        if( std::find( loadedFiles.begin(), loadedFiles.end(), source ) == loadedFiles.end() )
        {
            loadedFiles.push_back( source );
        }
    }
}

std::vector<std::string> loadedConfigFiles( const mx::app::appConfigurator &config )
{
    std::vector<std::string> loadedFiles;

    for( const auto &[name, target] : config.m_targets )
    {
        static_cast<void>( name );
        appendUniqueConfigSources( loadedFiles, target.sources );
    }

    for( const auto &[name, target] : config.m_unusedConfigs )
    {
        static_cast<void>( name );
        appendUniqueConfigSources( loadedFiles, target.sources );
    }

    return loadedFiles;
}

std::string joinConfigFiles( const std::vector<std::string> &files )
{
    if( files.empty() )
    {
        return "<none>";
    }

    std::string joined;

    for( size_t n = 0; n < files.size(); ++n )
    {
        if( n > 0 )
        {
            joined += ", ";
        }

        joined += files[n];
    }

    return joined;
}

std::string configValueSource( const mx::app::appConfigurator &config, const std::string &name )
{
    auto targetIt = config.m_targets.find( name );
    if( targetIt == config.m_targets.end() || !targetIt->second.set || targetIt->second.sources.empty() )
    {
        return "default";
    }

    return targetIt->second.sources.back();
}

std::string summarizeBaseConfigOverrides( const rtimvBase::startupConfig &settings,
                                          const mx::app::appConfigurator &config )
{
    std::vector<std::string> parts;

    auto addValue = [&]( const std::string &name, const std::string &value )
    { parts.push_back( std::format( "{}={} ({})", name, value, configValueSource( config, name ) ) ); };

    if( !settings.m_imageKeys[0].empty() )
    {
        addValue( "image.key", settings.m_imageKeys[0] );
    }

    if( !settings.m_imageKeys[1].empty() )
    {
        addValue( "dark.key", settings.m_imageKeys[1] );
    }

    if( !settings.m_imageKeys[2].empty() )
    {
        addValue( "mask.key", settings.m_imageKeys[2] );
    }

    if( !settings.m_imageKeys[3].empty() )
    {
        addValue( "satMask.key", settings.m_imageKeys[3] );
    }

    if( settings.m_updateTimeoutSet )
    {
        const auto updateTimeoutTarget = config.m_targets.find( "update.timeout" );
        const bool updateTimeoutExplicit =
            updateTimeoutTarget != config.m_targets.end() && updateTimeoutTarget->second.set;
        const std::string timeoutSource = updateTimeoutExplicit ? configValueSource( config, "update.timeout" )
                                                                : configValueSource( config, "update.fps" );
        parts.push_back( std::format( "update.timeout={} ({})", settings.m_updateTimeout, timeoutSource ) );
    }

    if( settings.m_updateCubeFPSSet )
    {
        addValue( "update.cubeFPS", std::to_string( settings.m_updateCubeFPS ) );
    }

    if( settings.m_colorbarSet )
    {
        addValue( "colorbar", settings.m_colorbarName );
    }

    if( settings.m_autoscaleSet )
    {
        addValue( "autoscale", boolString( settings.m_autoscale ) );
    }

    if( settings.m_scaleLimits.m_min )
    {
        addValue( "scale.min", std::format( "{}", *settings.m_scaleLimits.m_min ) );
    }
    if( settings.m_scaleLimits.m_max )
    {
        addValue( "scale.max", std::format( "{}", *settings.m_scaleLimits.m_max ) );
    }

    if( settings.m_darkSubSet )
    {
        addValue( "darksub", boolString( settings.m_darkSub ) );
    }

    if( settings.m_maskSet )
    {
        addValue( "mask", boolString( settings.m_mask ) );
    }

    if( settings.m_satLevelSet )
    {
        addValue( "satLevel", std::to_string( settings.m_satLevel ) );
    }

    if( settings.m_maskSatSet )
    {
        addValue( "masksat", boolString( settings.m_maskSat ) );
    }

    if( settings.m_mzmqAlwaysSet )
    {
        addValue( "mzmq.always", boolString( settings.m_mzmqAlways ) );
    }

    if( settings.m_mzmqServerSet )
    {
        addValue( "mzmq.server", settings.m_mzmqServer );
    }

    if( settings.m_mzmqPortSet )
    {
        addValue( "mzmq.port", std::to_string( settings.m_mzmqPort ) );
    }

    if( parts.empty() )
    {
        return "<none>";
    }

    std::string summary;

    for( size_t n = 0; n < parts.size(); ++n )
    {
        if( n > 0 )
        {
            summary += ", ";
        }

        summary += parts[n];
    }

    return summary;
}

struct rpcActivityGuard
{
    /// Session whose active-operation count was incremented before constructing the guard.
    rtimvServerThread *m_imageTh;

    /// Release an activity registration at the end of a handler or configuration.
    explicit rpcActivityGuard( rtimvServerThread *imageTh /**< [in] Registered session. */ ) : m_imageTh( imageTh )
    {
    }

    /// Mark the operation complete so idle cleanup can retire the session.
    ~rpcActivityGuard()
    {
        if( m_imageTh )
        {
            m_imageTh->rpcEnd();
        }
    }
};

/// Runs a unary RPC on the Qt thread that owns the session's image state.
class imageRpcReactor final : public grpc::ServerUnaryReactor
{
  public:
    /// Register the session before the dispatcher releases the client registry lock.
    explicit imageRpcReactor( rtimvServerThread *session /**< [in] Session protected by the registry lock. */ )
        : m_session( session )
    {
        m_session->rpcBegin();
    }

    /// Invoke a queued operation and initiate completion exactly once.
    void run( const std::function<Status( rtimvServerThread * )> &operation /**< [in] Operation to run. */ )
    {
        Status status;
        if( m_cancelled.load( std::memory_order_acquire ) )
        {
            status = Status( grpc::CANCELLED, "image request cancelled" );
        }
        else
        {
            try
            {
                if( m_session->asleep() )
                {
                    m_session->wakeup();
                }
                status = operation( m_session );
            }
            catch( const std::exception &error )
            {
                status = Status( grpc::INTERNAL, error.what() );
            }
        }
        Finish( status );
    }

  private:
    /// Record cancellation so the queued operation can skip its work.
    void OnCancel() override
    {
        m_cancelled.store( true, std::memory_order_release );
    }

    /// Release the session after gRPC finishes using the request, response, and reactor.
    void OnDone() override
    {
        m_session->rpcEnd();
        delete this;
    }

    rtimvServerThread *m_session; ///< Session held active through the completion callback.

    std::atomic<bool> m_cancelled{ false }; ///< Cancellation received while the operation was queued or running.
};
} // namespace

ServerUnaryReactor *rtimvServer::dispatchImageRpc( CallbackServerContext *context,
                                                   std::function<Status( rtimvServerThread * )> operation )
{
    rtimvServerThread *session = nullptr;
    imageRpcReactor *reactor = nullptr;
    { // mutex scope
        sharedLockT lock( m_clientMutex );
        auto client = m_clients.find( context->peer() );
        if( client == m_clients.end() || client->second == nullptr )
        {
            auto *failure = context->DefaultReactor();
            failure->Finish(
                Status( grpc::FAILED_PRECONDITION, client == m_clients.end() ? "not configured" : "reconnect" ) );
            return failure;
        }

        session = client->second;
        session->lastRequest( -1 );
        reactor = new imageRpcReactor( session );
    }

    const bool queued = QMetaObject::invokeMethod(
        session, [reactor, operation = std::move( operation )]() { reactor->run( operation ); }, Qt::QueuedConnection );
    if( !queued )
    {
        reactor->Finish( Status( grpc::UNAVAILABLE, "image session is unavailable" ) );
    }
    return reactor;
}

rtimvServer::configSpec::configSpec( const std::string &uri, const remote_rtimv::Config *config ) : m_uri( uri )
{
    if( config )
    {
        m_config = *config;
    }
}

rtimvServer::rtimvServer( int argc, char **argv, QObject *Parent ) : QObject( Parent )
{
    if( argv != nullptr && argv[0] != nullptr )
    {
        m_calledName = std::filesystem::path( argv[0] ).filename().string();
    }

    m_configPathCLBase_env = "RTIMV_CONFIG_PATH"; // Tells mx::application to look for this env var.
    config.m_sources = true;

    setup( argc, argv );

    if( doHelp )
    {
        help();
        exit( 0 );
    }

    m_jpegEncoder.setWorkerCount( m_jpegThreads );
    connect( this, SIGNAL( gotConfigure( const configSpec * ) ), this, SLOT( doConfigure( const configSpec * ) ) );

    m_serverThread = QThread::create( [this]() { startServer(); } );
    if( m_serverThread )
    {
        m_serverThread->start();
    }
}

rtimvServer::~rtimvServer()
{
}

void rtimvServer::setupConfig()
{
    rtimvBase::setupBaseConfig( config, false );

    config.add( "server.port",
                "p",
                "server.port",
                mx::app::argType::Required,
                "server",
                "port",
                false,
                "int",
                "Port the grpc server listens on." );

    config.add( "server.address",
                "",
                "server.address",
                mx::app::argType::Required,
                "server",
                "address",
                false,
                "string",
                "Host/interface address the grpc server listens on." );

    config.add( "server.jpegThreads",
                "",
                "server.jpegThreads",
                mx::app::argType::Required,
                "server",
                "jpegThreads",
                false,
                "int",
                "Maximum simultaneous JPEG encodes. Zero selects up to four workers, leaving one CPU for other work." );

    config.add( "image.timeout",
                "",
                "image.timeout",
                mx::app::argType::Required,
                "image",
                "timeout",
                false,
                "real",
                "Time to wait for a new image to be ready before timing out, in s.  Default is 1 s." );

    config.add( "image.sleep",
                "",
                "image.sleep",
                mx::app::argType::Required,
                "image",
                "sleep",
                false,
                "int",
                "Time to sleep while waiting for a new image, in ms.  Default is 100 ms." );

    config.add( "client.sleep",
                "",
                "client.sleep",
                mx::app::argType::Required,
                "client",
                "sleep",
                false,
                "real",
                "Time in seconds after which a thread with no requests will be put to sleep.  Default is 10 s." );

    config.add( "client.disconnect",
                "",
                "client.disconnect",
                mx::app::argType::Required,
                "client",
                "disconnect",
                false,
                "real",
                "Time in seconds after which a thread with no requests will be disconnected. Default is 120 s." );

    config.add( "quality",
                "",
                "quality",
                mx::app::argType::Required,
                "",
                "quality",
                false,
                "int",
                "Default JPEG quality for served images when no per-image quality is configured." );
}

void rtimvServer::loadConfig()
{
    rtimvBase::loadBaseConfig( m_baseConfigDefaults, config );

    config( m_port, "server.port" );
    config( m_serverAddress, "server.address" );
    config( m_jpegThreads, "server.jpegThreads" );
    if( m_jpegThreads <= 0 )
    {
        m_jpegThreads = std::clamp( QThread::idealThreadCount() - 1, 1, 4 );
    }
    config( m_waitTimeout, "image.timeout" );
    config( m_waitSleep, "image.sleep" );
    config( m_clientSleep, "client.sleep" );
    config( m_clientDisconnect, "client.disconnect" );
    config( m_qualityDefault, "quality" );
    m_qualityDefault = std::clamp( m_qualityDefault, 0, 100 );

    if( m_baseConfigDefaults.m_logAppNameSet )
    {
        m_logAppName = m_baseConfigDefaults.m_logAppName;
    }

    rtimv::logContext serverCtx;
    serverCtx.calledName = m_calledName;
    serverCtx.includeAppName = m_logAppName;

    std::string configPathEnvValue;
    if( !m_configPathCLBase_env.empty() )
    {
        const char *envValue = std::getenv( m_configPathCLBase_env.c_str() );
        if( envValue != nullptr )
        {
            configPathEnvValue = envValue;
        }
    }

    const std::vector<std::string> configFiles = loadedConfigFiles( config );

    std::string logAppNameSource = configValueSource( config, "log.appname" );
    if( config.isSet( "no-log-appname" ) )
    {
        bool noLogAppName = false;
        config( noLogAppName, "no-log-appname" );
        if( noLogAppName )
        {
            logAppNameSource = configValueSource( config, "no-log-appname" );
        }
    }

    std::cout << rtimv::formatLogMessage(
                     serverCtx,
                     std::format( "config env {}={}", m_configPathCLBase_env, quotedOrUnset( configPathEnvValue ) ) )
              << '\n';

    std::cout << rtimv::formatLogMessage( serverCtx,
                                          std::format( "config paths: global={} user={} local={} command_line_base={} "
                                                       "command_line={}",
                                                       quotedOrUnset( m_configPathGlobal ),
                                                       quotedOrUnset( m_configPathUser ),
                                                       quotedOrUnset( m_configPathLocal ),
                                                       quotedOrUnset( m_configPathCLBase ),
                                                       quotedOrUnset( m_configPathCL ) ) )
              << '\n';

    std::cout << rtimv::formatLogMessage( serverCtx,
                                          std::format( "loaded config files: {}", joinConfigFiles( configFiles ) ) )
              << '\n';

    std::cout << rtimv::formatLogMessage(
                     serverCtx,
                     std::format( "effective config: server.address={} ({}) server.port={} ({}) server.jpegThreads={} "
                                  "({}) image.timeout={} ({}) image.sleep={} ({})",
                                  m_serverAddress,
                                  configValueSource( config, "server.address" ),
                                  m_port,
                                  configValueSource( config, "server.port" ),
                                  m_jpegThreads,
                                  configValueSource( config, "server.jpegThreads" ),
                                  m_waitTimeout,
                                  configValueSource( config, "image.timeout" ),
                                  m_waitSleep,
                                  configValueSource( config, "image.sleep" ) ) )
              << '\n';

    std::cout << rtimv::formatLogMessage(
                     serverCtx,
                     std::format( "effective config: client.sleep={} ({}) client.disconnect={} ({}) quality={} ({}) "
                                  "log.appname={} ({})",
                                  m_clientSleep,
                                  configValueSource( config, "client.sleep" ),
                                  m_clientDisconnect,
                                  configValueSource( config, "client.disconnect" ),
                                  m_qualityDefault,
                                  configValueSource( config, "quality" ),
                                  boolString( m_logAppName ),
                                  logAppNameSource ) )
              << '\n';

    std::cout << rtimv::formatLogMessage( serverCtx,
                                          std::format( "rtimvBase default overrides: {}",
                                                       summarizeBaseConfigOverrides( m_baseConfigDefaults, config ) ) )
              << '\n';
}

void rtimvServer::startServer()
{
    std::string server_address = std::format( "{}:{}", m_serverAddress, m_port );

    grpc::EnableDefaultHealthCheckService( true );

    grpc::reflection::InitProtoReflectionServerBuilderPlugin();

    ServerBuilder builder;
    // Listen on the given address without any authentication mechanism.
    builder.AddListeningPort( server_address, grpc::InsecureServerCredentials() );

    // Register "service" as the instance through which we'll communicate with
    // clients. In this case it corresponds to an *synchronous* service.
    builder.RegisterService( this );

    // Finally assemble the server.
    std::unique_ptr<Server> server( builder.BuildAndStart() );
    rtimv::logContext serverCtx;
    serverCtx.calledName = m_calledName;
    serverCtx.includeAppName = m_logAppName;
    serverCtx.image0 = "";
    std::cout << rtimv::formatLogMessage( serverCtx, std::format( "listening on {}", server_address ) ) << '\n';

    while( 1 )
    {
        // We need a shared lock b/c we're iterating and accessing the threads
        sharedLockT slock( m_clientMutex );

        auto client = m_clients.begin();
        while( client != m_clients.end() )
        {
            auto imageTh = client->second;

            if( imageTh == nullptr )
            {
                std::string ckey = client->first;
                std::cerr << rtimv::formatServerLogMessage(
                                 m_calledName, m_logAppName, ckey, "unknown", "null client thread entry" )
                          << '\n';

                // get key, give up shared mutex, get exclusive lock, then delete using key lookup.

                slock.unlock();

                uniqueLockT ulock( m_clientMutex );

                auto staleClient = m_clients.find( ckey );
                if( staleClient != m_clients.end() && staleClient->second == nullptr )
                {
                    m_clients.erase( staleClient );
                }

                break; // give up mutex and start loop over
            }
            else
            {
                const double slr = imageTh->sinceLastRequest();
                const size_t pendingRequests = imageTh->pendingImageRequests();
                if( pendingRequests > 0 )
                {
                    QMetaObject::invokeMethod(
                        imageTh,
                        [imageTh, timeout = m_waitTimeout]() { imageTh->prunePendingImageRequests( timeout ); },
                        Qt::QueuedConnection );
                }

                if( slr > m_clientDisconnect )
                {
                    if( imageTh->rpcActive() > 0 || pendingRequests > 0 )
                    {
                        ++client;
                        continue;
                    }

                    const std::string ckey = client->first;
                    slock.unlock();

                    // A handler may have acquired the session while the shared lock was held.
                    rtimvServerThread *staleThread = nullptr;
                    { // mutex scope
                        uniqueLockT ulock( m_clientMutex );
                        auto staleClient = m_clients.find( ckey );
                        if( staleClient != m_clients.end() && staleClient->second == imageTh &&
                            imageTh->sinceLastRequest() > m_clientDisconnect && imageTh->rpcActive() == 0 &&
                            imageTh->pendingImageRequests() == 0 )
                        {
                            staleThread = imageTh;
                            m_clients.erase( staleClient );
                        }
                    }

                    if( staleThread != nullptr )
                    {
                        const std::string image0 = image0OrUnknown( staleThread );
                        if( staleThread->isRunning() )
                        {
                            connect( staleThread, &QThread::finished, staleThread, &QObject::deleteLater );
                            staleThread->quit();
                        }
                        else
                        {
                            staleThread->deleteLater();
                        }
                        std::cout << rtimv::formatServerLogMessage(
                                         m_calledName, m_logAppName, ckey, image0, "disconnected" )
                                  << '\n';
                    }

                    break; // give up mutex and start loop over
                }
                else if( slr > m_clientSleep )
                {
                    if( pendingRequests == 0 && imageTh->rpcActive() == 0 && !imageTh->asleep() )
                    {
                        imageTh->emit_gotosleep();
                    }
                }
            }

            ++client;
        }

        if( slock.owns_lock() )
        {
            slock.unlock();
        }

        mx::sys::sleep( 1 );
    }
}

ServerUnaryReactor *rtimvServer::Configure( CallbackServerContext *context,
                                            const remote_rtimv::Config *config,
                                            remote_rtimv::ConfigResult *result )
{
    const std::string peer = context->peer();
    const std::string reqImage0 = config ? config->image_key() : "";
    result->set_client_id( peer );

    { // mutex scope
        sharedLockT lock( m_clientMutex );
        if( m_clients.find( peer ) != m_clients.end() )
        {
            std::cerr << rtimv::formatServerLogMessage(
                             m_calledName, m_logAppName, peer, reqImage0, "attempt to reconfigure" )
                      << '\n';
            result->set_result( -2 );
        }
    }

    if( result->result() != -2 )
    {
        configSpec *cspec = new configSpec( peer, config );
        emit gotConfigure( cspec );

        // Now we wait for configuration to finish
        bool seenClient = false;
        while( true )
        {
            int configured = 0;
            bool haveClient = false;
            {
                sharedLockT lock( m_clientMutex );
                auto clientIt = m_clients.find( peer );
                if( clientIt != m_clients.end() )
                {
                    haveClient = true;
                    seenClient = true;

                    if( clientIt->second == nullptr )
                    {
                        std::cerr << rtimv::formatServerLogMessage( m_calledName,
                                                                    m_logAppName,
                                                                    peer,
                                                                    reqImage0,
                                                                    "null thread during configure wait" )
                                  << '\n';
                        configured = -1;
                    }
                    else
                    {
                        configured = clientIt->second->configured();
                    }
                }
            }

            if( !haveClient && seenClient )
            {
                ServerUnaryReactor *reactor = context->DefaultReactor();
                reactor->Finish( grpc::Status( grpc::INTERNAL, "client disappeared during configure" ) );
                return reactor;
            }

            if( configured != 0 )
            {
                result->set_result( configured == 1 ? 0 : -1 );
                break;
            }

            mx::sys::milliSleep( 50 );
        }
    }

    ServerUnaryReactor *reactor = context->DefaultReactor();
    reactor->Finish( Status::OK );

    return reactor;
}

ServerUnaryReactor *rtimvServer::SetColorbar( CallbackServerContext *context,
                                              const remote_rtimv::ColorbarRequest *request,
                                              remote_rtimv::ColorbarResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 rtimv::colorbar cb = rtimv::grpc2colorbar( request->colorbar() );

                                 if( cb != static_cast<rtimv::colorbar>( -1 ) )
                                 {
                                     imageTh->mtxUL_load_colorbar( cb, request->update() );
                                 }
                                 else
                                 {
                                     return grpc::Status( grpc::INVALID_ARGUMENT, "invalid color bar" );
                                 }

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetColormode( CallbackServerContext *context,
                                               const remote_rtimv::ColormodeRequest *request,
                                               remote_rtimv::ColormodeResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 rtimv::colormode cm = rtimv::grpc2colormode( request->colormode() );

                                 if( cm != static_cast<rtimv::colormode>( -1 ) )
                                 {
                                     imageTh->mtxUL_colormode( cm );

                                     return Status::OK;
                                 }
                                 else
                                 {
                                     imageTh->mtxUL_colormode( rtimv::colormode::minmaxglobal );
                                     return grpc::Status( grpc::INVALID_ARGUMENT, "invalid color mode" );
                                 }
                             } );
}

ServerUnaryReactor *rtimvServer::SetColorstretch( CallbackServerContext *context,
                                                  const remote_rtimv::ColorstretchRequest *request,
                                                  remote_rtimv::ColorstretchResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 rtimv::stretch cs = rtimv::grpc2stretch( request->colorstretch() );

                                 if( cs != static_cast<rtimv::stretch>( -1 ) )
                                 {
                                     imageTh->stretch( cs );
                                     return Status::OK;
                                 }
                                 else
                                 {
                                     return grpc::Status( grpc::INVALID_ARGUMENT, "invalid color stretch" );
                                 }
                             } );
}

ServerUnaryReactor *rtimvServer::SetMinScale( CallbackServerContext *context,
                                              const remote_rtimv::ScaleRequest *request,
                                              remote_rtimv::ScaleResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 reply->set_state_revision( imageTh->setScaleLimit( false, request->value() ) );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetMaxScale( CallbackServerContext *context,
                                              const remote_rtimv::ScaleRequest *request,
                                              remote_rtimv::ScaleResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 reply->set_state_revision( imageTh->setScaleLimit( true, request->value() ) );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetImageTimeout( CallbackServerContext *context,
                                                  const remote_rtimv::ImageTimeoutRequest *request,
                                                  remote_rtimv::ImageTimeoutResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->imageTimeout( request->timeout() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetQuality( CallbackServerContext *context,
                                             const remote_rtimv::QualityRequest *request,
                                             remote_rtimv::QualityResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->quality( request->quality() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::Restretch( CallbackServerContext *context,
                                            const remote_rtimv::RestretchRequest *request,
                                            remote_rtimv::RestretchResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( request );
                                 static_cast<void>( reply );

                                 imageTh->mtxUL_reStretch();

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetAutoscale( CallbackServerContext *context,
                                               const remote_rtimv::AutoscaleRequest *request,
                                               remote_rtimv::AutoscaleResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->mtxUL_autoScale( request->autoscale() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetSubDark( CallbackServerContext *context,
                                             const remote_rtimv::SubDarkRequest *request,
                                             remote_rtimv::SubDarkResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->subtractDark( request->subtract_dark() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetApplyMask( CallbackServerContext *context,
                                               const remote_rtimv::ApplyMaskRequest *request,
                                               remote_rtimv::ApplyMaskResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->applyMask( request->apply_mask() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetApplySatMask( CallbackServerContext *context,
                                                  const remote_rtimv::ApplySatMaskRequest *request,
                                                  remote_rtimv::ApplySatMaskResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->applySatMask( request->apply_sat_mask() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetHPFilter( CallbackServerContext *context,
                                              const remote_rtimv::HPFilterRequest *request,
                                              remote_rtimv::HPFilterResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 rtimv::hpFilter filter = rtimv::grpc2hpFilter( request->hp_filter() );

                                 if( filter != static_cast<rtimv::hpFilter>( -1 ) )
                                 {
                                     imageTh->hpFilter( filter );
                                     return Status::OK;
                                 }
                                 else
                                 {
                                     return grpc::Status( grpc::INVALID_ARGUMENT, "invalid HP filter" );
                                 }
                             } );
}

ServerUnaryReactor *rtimvServer::SetHPFW( CallbackServerContext *context,
                                          const remote_rtimv::FilterWidthRequest *request,
                                          remote_rtimv::FilterWidthResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->hpfFW( request->width() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetApplyHPFilter( CallbackServerContext *context,
                                                   const remote_rtimv::ApplyFilterRequest *request,
                                                   remote_rtimv::ApplyFilterResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->applyHPFilter( request->apply_filter() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetLPFilter( CallbackServerContext *context,
                                              const remote_rtimv::LPFilterRequest *request,
                                              remote_rtimv::LPFilterResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 rtimv::lpFilter filter = rtimv::grpc2lpFilter( request->lp_filter() );

                                 if( filter != static_cast<rtimv::lpFilter>( -1 ) )
                                 {
                                     imageTh->lpFilter( filter );
                                     return Status::OK;
                                 }
                                 else
                                 {
                                     return grpc::Status( grpc::INVALID_ARGUMENT, "invalid LP filter" );
                                 }
                             } );
}

ServerUnaryReactor *rtimvServer::SetLPFW( CallbackServerContext *context,
                                          const remote_rtimv::FilterWidthRequest *request,
                                          remote_rtimv::FilterWidthResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->lpfFW( request->width() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetApplyLPFilter( CallbackServerContext *context,
                                                   const remote_rtimv::ApplyFilterRequest *request,
                                                   remote_rtimv::ApplyFilterResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 imageTh->applyLPFilter( request->apply_filter() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::Ping( CallbackServerContext *context,
                                       const remote_rtimv::PingRequest *request,
                                       remote_rtimv::PingResponse *reply )
{
    static_cast<void>( request );
    static_cast<void>( reply );

    ServerUnaryReactor *reactor = context->DefaultReactor();

    sharedLockT slock( m_clientMutex );

    auto clientIt = m_clients.find( context->peer() );
    if( clientIt == m_clients.end() )
    {
        reactor->Finish( grpc::Status( grpc::FAILED_PRECONDITION, "not configured" ) );
        return reactor;
    }

    rtimvServerThread *imageTh = clientIt->second;
    if( imageTh == nullptr )
    {
        reactor->Finish( grpc::Status( grpc::FAILED_PRECONDITION, "reconnect" ) );
        return reactor;
    }

    reactor->Finish( Status::OK );
    return reactor;
}

ServerUnaryReactor *rtimvServer::ImagePlease( CallbackServerContext *context,
                                              const remote_rtimv::ImageRequest *request,
                                              remote_rtimv::Image *reply )
{
    sharedLockT slock( m_clientMutex );

    auto clientIt = m_clients.find( context->peer() );
    if( clientIt == m_clients.end() )
    {
        ServerUnaryReactor *reactor = context->DefaultReactor();
        reactor->Finish( grpc::Status( grpc::FAILED_PRECONDITION, "not configured" ) );
        return reactor;
    }

    rtimvServerThread *imageTh = clientIt->second;
    if( imageTh == nullptr )
    {
        ServerUnaryReactor *reactor = context->DefaultReactor();
        reactor->Finish( grpc::Status( grpc::FAILED_PRECONDITION, "reconnect" ) );
        return reactor;
    }

    imageTh->lastRequest( -1 );

    ServerUnaryReactor *reactor = imageTh->newImagePleaseReactor( reply, *request );

    return reactor;
}

ServerUnaryReactor *rtimvServer::SetGlobalStats( CallbackServerContext *context,
                                                 const remote_rtimv::GlobalStatsRequest *request,
                                                 remote_rtimv::GlobalStatsResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->mtxUL_globalStats( request->enabled(), request->use_mask() );
                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::SetApplyMTF( CallbackServerContext *context,
                                              const remote_rtimv::ApplyMTFRequest *request,
                                              remote_rtimv::ApplyMTFResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->applyMTF( request->apply_mtf() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::UpdateCube( CallbackServerContext *context,
                                             const remote_rtimv::UpdateCubeRequest *request,
                                             remote_rtimv::UpdateCubeResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( request );
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->updateCube();

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::CubeDir( CallbackServerContext *context,
                                          const remote_rtimv::CubeDirRequest *request,
                                          remote_rtimv::CubeDirResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->cubeDir( request->dir() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::CubeFrame( CallbackServerContext *context,
                                            const remote_rtimv::CubeFrameRequest *request,
                                            remote_rtimv::CubeFrameResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->cubeFrame( request->frame() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::CubeFrameDelta( CallbackServerContext *context,
                                                 const remote_rtimv::CubeFrameDeltaRequest *request,
                                                 remote_rtimv::CubeFrameDeltaResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( reply );

                                 if( !imageTh->connected() )
                                 {
                                     return Status::OK;
                                 }

                                 imageTh->cubeFrameDelta( request->delta() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *
rtimvServer::GetPixel( CallbackServerContext *context, const remote_rtimv::Coord *request, remote_rtimv::Pixel *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 float value = 0;
                                 reply->set_valid( imageTh->readPixel( request->x(), request->y(), value ) );
                                 reply->set_value( value );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::GetImageName( CallbackServerContext *context,
                                               const remote_rtimv::ImageNameRequest *request,
                                               remote_rtimv::ImageNameResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 uint32_t n = request->image();
                                 if( n >= 4 )
                                 {
                                     reply->set_valid( false );
                                     reply->set_name( "" );
                                     return Status::OK;
                                 }

                                 reply->set_valid( true );
                                 reply->set_name( imageTh->imageName( n ) );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::GetInfo( CallbackServerContext *context,
                                          const remote_rtimv::InfoRequest *request,
                                          remote_rtimv::InfoResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 uint32_t n = request->image();
                                 std::vector<std::string> info = imageTh->info( n );
                                 if( info.size() == 0 )
                                 {
                                     reply->set_valid( false );
                                 }
                                 else
                                 {
                                     reply->set_valid( true );
                                     for( size_t i = 0; i < info.size(); ++i )
                                     {
                                         reply->add_info( info[i] );
                                     }
                                 }

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::GetAges( CallbackServerContext *context,
                                          const remote_rtimv::AgesRequest *request,
                                          remote_rtimv::AgesResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( request );

                                 const double now = mx::sys::get_curr_time();
                                 for( size_t n = 0; n < 4; ++n )
                                 {
                                     remote_rtimv::ImageAge *age = reply->add_ages();
                                     if( imageTh->imageValid( n ) )
                                     {
                                         const double imageTime = imageTh->imageTime( n );
                                         if( std::isfinite( imageTime ) && imageTime > 0 )
                                         {
                                             age->set_valid( true );
                                             age->set_seconds( std::max( 0.0, now - imageTime ) );
                                         }
                                     }
                                 }

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::GetImageNo( CallbackServerContext *context,
                                             const remote_rtimv::ImageNoRequest *request,
                                             remote_rtimv::ImageNoResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 // Check if image has been found
                                 if( !imageTh->connected() )
                                 {
                                     reply->set_valid( false );
                                     reply->set_no( 0 );
                                     return Status::OK;
                                 }

                                 uint32_t n = request->image();
                                 if( n >= imageTh->nz() )
                                 {
                                     reply->set_valid( false );
                                     reply->set_no( 0 );
                                     return Status::OK;
                                 }

                                 reply->set_valid( true );
                                 reply->set_no( imageTh->imageNo( n ) );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::ColorBox( CallbackServerContext *context,
                                           const remote_rtimv::Box *request,
                                           remote_rtimv::MinvalMaxval *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 // Check if image has been found
                                 if( !imageTh->connected() )
                                 {
                                     reply->set_valid( false );
                                     reply->set_min( 0 );
                                     reply->set_max( 0 );
                                     return Status::OK;
                                 }

                                 imageTh->colorBox_i0( request->upper_left().x() );
                                 imageTh->colorBox_j0( request->upper_left().y() );

                                 imageTh->colorBox_i1( request->lower_right().x() );
                                 imageTh->colorBox_j1( request->lower_right().y() );

                                 imageTh->mtxUL_colormode( rtimv::colormode::minmaxbox );

                                 reply->set_valid( true );
                                 reply->set_min( imageTh->colorBox_min() );
                                 reply->set_max( imageTh->colorBox_max() );

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::Recolor( CallbackServerContext *context,
                                          const remote_rtimv::RecolorRequest *request,
                                          remote_rtimv::RecolorResponse *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 static_cast<void>( request );
                                 static_cast<void>( reply );

                                 imageTh->mtxUL_recolor();

                                 return Status::OK;
                             } );
}

ServerUnaryReactor *rtimvServer::StatsBox( CallbackServerContext *context,
                                           const remote_rtimv::Box *request,
                                           remote_rtimv::StatsValues *reply )
{
    return dispatchImageRpc( context,
                             [request, reply]( rtimvServerThread *imageTh )
                             {
                                 if( !imageTh->connected() )
                                 {
                                     reply->set_valid( false );
                                     return Status::OK;
                                 }

                                 if( request->lower_right().x() <= request->upper_left().x() ||
                                     request->lower_right().y() <= request->upper_left().y() )
                                 {
                                     imageTh->statsBox( false );
                                     reply->set_valid( true );
                                     reply->set_i0( imageTh->statsBox_i0() );
                                     reply->set_i1( imageTh->statsBox_i1() );
                                     reply->set_j0( imageTh->statsBox_j0() );
                                     reply->set_j1( imageTh->statsBox_j1() );
                                     reply->set_min( imageTh->statsBox_min() );
                                     reply->set_max( imageTh->statsBox_max() );
                                     reply->set_mean( imageTh->statsBox_mean() );
                                     reply->set_median( imageTh->statsBox_median() );

                                     return Status::OK;
                                 }

                                 imageTh->statsBox_i0( request->upper_left().x() );
                                 imageTh->statsBox_j0( request->upper_left().y() );
                                 imageTh->statsBox_i1( request->lower_right().x() );
                                 imageTh->statsBox_j1( request->lower_right().y() );
                                 imageTh->statsBox( true );
                                 imageTh->mtxUL_calcStatsBox();

                                 reply->set_valid( true );
                                 reply->set_i0( imageTh->statsBox_i0() );
                                 reply->set_i1( imageTh->statsBox_i1() );
                                 reply->set_j0( imageTh->statsBox_j0() );
                                 reply->set_j1( imageTh->statsBox_j1() );
                                 reply->set_min( imageTh->statsBox_min() );
                                 reply->set_max( imageTh->statsBox_max() );
                                 reply->set_mean( imageTh->statsBox_mean() );
                                 reply->set_median( imageTh->statsBox_median() );

                                 return Status::OK;
                             } );
}

void rtimvServer::doConfigure( const configSpec *cspec )
{
    std::string uri = cspec->m_uri;
    std::string reqImage0 = cspec->m_config.image_key();

    std::shared_ptr<std::vector<std::string>> argv = std::make_shared<std::vector<std::string>>();

    argv->push_back( "rst" );

    if( cspec->m_config.file() != "" )
    {
        argv->push_back( "-c" );
        argv->push_back( cspec->m_config.file() );
    }

    rtimvBase::appendBaseConfigArgs( *argv, m_baseConfigDefaults );

    if( cspec->m_config.image_key() != "" )
    {
        argv->push_back( "--image.key" );
        argv->push_back( cspec->m_config.image_key() );
    }

    if( cspec->m_config.dark_key() != "" )
    {
        argv->push_back( "--dark.key" );
        argv->push_back( cspec->m_config.dark_key() );
    }

    if( cspec->m_config.mask_key() != "" )
    {
        argv->push_back( "--mask.key" );
        argv->push_back( cspec->m_config.mask_key() );
    }

    if( cspec->m_config.sat_mask_key() != "" )
    {
        argv->push_back( "--satMask.key" );
        argv->push_back( cspec->m_config.sat_mask_key() );
    }

    if( cspec->m_config.update_timeout_set() )
    {
        argv->push_back( "--update.timeout" );
        argv->push_back( std::to_string( cspec->m_config.update_timeout() ) );
    }

    if( cspec->m_config.update_cube_fps_set() )
    {
        argv->push_back( "--update.cubeFPS" );
        argv->push_back( std::to_string( cspec->m_config.update_cube_fps() ) );
    }

    if( cspec->m_config.colorbar_set() )
    {
        rtimv::colorbar cb = rtimv::grpc2colorbar( cspec->m_config.colorbar() );

        if( cb != static_cast<rtimv::colorbar>( -1 ) )
        {
            argv->push_back( "--colorbar" );
            argv->push_back( std::string( rtimv::colorbarName( cb ) ) );
        }
    }

    if( cspec->m_config.autoscale_set() )
    {
        argv->push_back( cspec->m_config.autoscale() ? "--autoscale" : "--autoscale=false" );
    }

    rtimv::scaleLimits scale;
    if( cspec->m_config.min_scale_data_set() )
    {
        scale.m_min = cspec->m_config.min_scale_data();
    }
    if( cspec->m_config.max_scale_data_set() )
    {
        scale.m_max = cspec->m_config.max_scale_data();
    }
    rtimv::appendScaleLimitsArgs( *argv, scale );

    if( cspec->m_config.darksub_set() )
    {
        argv->push_back( cspec->m_config.darksub() ? "--darksub" : "--darksub=false" );
    }

    if( cspec->m_config.apply_mask_set() )
    {
        argv->push_back( cspec->m_config.apply_mask() ? "--mask=true" : "--mask=false" );
    }

    if( cspec->m_config.satlevel_set() )
    {
        argv->push_back( "--satLevel" );
        argv->push_back( std::to_string( cspec->m_config.satlevel() ) );
    }

    if( cspec->m_config.mask_sat_set() )
    {
        argv->push_back( cspec->m_config.mask_sat() ? "--masksat" : "--masksat=false" );
    }

    if( cspec->m_config.mzmq_always_set() )
    {
        argv->push_back( cspec->m_config.mzmq_always() ? "--mzmq.always" : "--mzmq.always=false" );
    }

    if( cspec->m_config.mzmq_server() != "" )
    {
        argv->push_back( "--mzmq.server" );
        argv->push_back( cspec->m_config.mzmq_server() );
    }

    if( cspec->m_config.mzmq_port_set() )
    {
        argv->push_back( "--mzmq.port" );
        argv->push_back( std::to_string( cspec->m_config.mzmq_port() ) );
    }

    if( cspec->m_config.quality_set() )
    {
        argv->push_back( "--quality" );
        argv->push_back( std::to_string( cspec->m_config.quality() ) );
    }

    delete cspec;

    rtimvServerThread *imageTh;
    { // mutex scope
        uniqueLockT ulock( m_clientMutex );

        if( m_clients.count( uri ) > 0 )
        {
            std::cerr << rtimv::formatServerLogMessage(
                             m_calledName, m_logAppName, uri, reqImage0, "already configured" )
                      << '\n';
            return;
        }

        auto session = std::make_unique<rtimvServerThread>(
            uri, argv, m_qualityDefault, m_calledName, m_logAppName, m_jpegEncoder );
        m_clients.insert( clientT( uri, session.get() ) );
        imageTh = session.release();
        imageTh->rpcBegin();
    }
    rpcActivityGuard configurationGuard( imageTh );

    imageTh->configure();

    if( imageTh->configured() == 1 )
    {
        imageTh->start();
        imageTh->lastRequest( -1 ); // sets to now

        std::cout << rtimv::formatServerLogMessage(
                         m_calledName, m_logAppName, uri, image0OrUnknown( imageTh ), "configured" )
                  << '\n';
    }
    else
    {
        std::cerr << rtimv::formatServerLogMessage(
                         m_calledName, m_logAppName, uri, image0OrUnknown( imageTh ), "configuration failed" )
                  << '\n';
        ///\todo should we delete here?
    }
}
