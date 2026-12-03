/** \file rtimvBase.cpp
 * \brief Definitions for the rtimvBase class
 *
 *
 */

#include "rtimvBase.hpp"
#include "rtimvBaseObject.hpp"
#include "rtimvLog.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <optional>

#ifdef MXLIB_MILK
    #include "images/shmimImage.hpp"
#endif

#include "images/fitsImage.hpp"
#include "images/fitsDirectory.hpp"
#ifdef RTIMV_MZMQ_ENABLED
    #include "images/mzmqImage.hpp"
#endif

#include <mx/ioutils/stringUtils.hpp>
#include <mx/math/vectorUtils.hpp>
#include <QCoreApplication>
#include <QThread>

// #define RTIMV_DEBUG_BREADCRUMB std::cerr << __FILE__ << " " << __LINE__ << "\n";
#define RTIMV_DEBUG_BREADCRUMB

namespace
{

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

rtimvBase::rtimvBase()
{
    m_foundation = new rtimvBaseObject( this, nullptr );
}

rtimvBase::~rtimvBase()
{
    const auto shutdownImages = [this]()
    {
        if( m_foundation )
        {
            m_foundation->shutdown();
        }

        // A source can still have a worker using m_rawMutex until its destructor returns.
        for( auto *image : m_images )
        {
            delete image;
        }
        m_images.clear();
    };

    if( m_foundation && m_foundation->thread() != QThread::currentThread() )
    {
        QMetaObject::invokeMethod( m_foundation, shutdownImages, Qt::BlockingQueuedConnection );
    }
    else
    {
        shutdownImages();
    }

    if( m_calDataRaw != nullptr )
    {
        delete[] m_calDataRaw;
        m_calDataRaw = nullptr;
        m_calData = nullptr;
    }

    if( m_satData != nullptr )
    {
        delete[] m_satData;
        m_satData = nullptr;
    }

    if( m_qim != nullptr )
    {
        delete m_qim;
        m_qim = nullptr;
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

void rtimvBase::setupBaseConfig( mx::app::appConfigurator &configurator, bool includeShortOptions )
{
    const char *mzmqAlwaysShort = includeShortOptions ? "Z" : "";
    const char *mzmqServerShort = includeShortOptions ? "s" : "";
    const char *mzmqPortShort = includeShortOptions ? "p" : "";

    configurator.add( "image.key",
                      "",
                      "image.key",
                      mx::app::argType::Required,
                      "image",
                      "key",
                      false,
                      "string",
                      "The main image key. Specifies the protocol, location, and name of the main image." );

    configurator.add( "dark.key",
                      "",
                      "dark.key",
                      mx::app::argType::Required,
                      "dark",
                      "key",
                      false,
                      "string",
                      "The dark image key. Specifies the protocol, location, and name of the dark image." );

    configurator.add( "mask.key",
                      "",
                      "mask.key",
                      mx::app::argType::Required,
                      "mask",
                      "key",
                      false,
                      "string",
                      "The mask image key. Specifies the protocol, location, and name of the mask image." );

    configurator.add( "satMask.key",
                      "",
                      "satMask.key",
                      mx::app::argType::Required,
                      "satMask",
                      "key",
                      false,
                      "string",
                      "The saturation mask image key. Specifies the protocol, location, "
                      "and name of the saturation mask image." );

    configurator.add( "update.fps",
                      "",
                      "update.fps",
                      mx::app::argType::Required,
                      "update",
                      "fps",
                      false,
                      "real",
                      "Specify the image update timeout in FPS.  Overridden by update.timeout if set." );

    configurator.add( "update.timeout",
                      "",
                      "update.timeout",
                      mx::app::argType::Required,
                      "update",
                      "timeout",
                      false,
                      "real",
                      "Specify the image update timeout in ms.  Default is 50 ms (20 FPS). Overrides update.fps." );

    configurator.add( "update.cubeFPS",
                      "",
                      "update.cubeFPS",
                      mx::app::argType::Required,
                      "update",
                      "cubeFPS",
                      false,
                      "real",
                      "Specify the image cube update rate in FPS.  Default is 20 FPS." );

    configurator.add(
        "colorbar",
        "",
        "colorbar",
        mx::app::argType::Required,
        "",
        "colorbar",
        false,
        "string",
        "Set the startup colorbar. Valid values are grey, jet, hot, heat, bb, bone, red, green, and blue." );

    configurator.add( "autoscale",
                      "",
                      "autoscale",
                      mx::app::argType::Optional,
                      "",
                      "autoscale",
                      false,
                      "bool",
                      "Set autoscaling at startup. Bare --autoscale is true; also accepts =true or =false." );

    rtimv::setupScaleLimitsConfig( configurator );

    configurator.add( "darksub",
                      "",
                      "darksub",
                      mx::app::argType::Optional,
                      "",
                      "darksub",
                      false,
                      "bool",
                      "Set dark subtraction at startup. Bare --darksub is true; also accepts =true or =false. "
                      "If a dark is supplied, darksub is otherwise on." );

    configurator.add( "mask",
                      "",
                      "mask",
                      mx::app::argType::Required,
                      "",
                      "mask",
                      false,
                      "bool",
                      "Set ordinary image masking at startup. Use --mask=true or =false. "
                      "If a mask is supplied, masking is otherwise on. Independent of stats.global and stats.mask." );

    configurator.add( "satLevel",
                      "",
                      "satLevel",
                      mx::app::argType::Required,
                      "",
                      "satLevel",
                      false,
                      "float",
                      "The saturation level for this camera" );

    configurator.add( "masksat",
                      "",
                      "masksat",
                      mx::app::argType::Optional,
                      "",
                      "masksat",
                      false,
                      "bool",
                      "Set sat-masking at startup. Bare --masksat is true; also accepts =true or =false. "
                      "If a saturation mask is supplied, masksat is otherwise on." );

    configurator.add( "stats.global",
                      "",
                      "stats.global",
                      mx::app::argType::Required,
                      "stats",
                      "global",
                      false,
                      "bool",
                      "Enable global statistics at startup. Use --stats.global=true or =false. Default is false." );

    configurator.add( "stats.mask",
                      "",
                      "stats.mask",
                      mx::app::argType::Required,
                      "stats",
                      "mask",
                      false,
                      "bool",
                      "Restrict global statistics to pixels where the ordinary mask equals 1. Default is true." );

    configurator.add( "mzmq.always",
                      mzmqAlwaysShort,
                      "mzmq.always",
                      mx::app::argType::Optional,
                      "mzmq",
                      "always",
                      false,
                      "bool",
                      "Set whether milkzmq is the protocol for bare image names. Bare --mzmq.always is true; "
                      "also accepts =true or =false. Note that local shmims can not be used if this is set." );

    configurator.add( "mzmq.server",
                      mzmqServerShort,
                      "mzmq.server",
                      mx::app::argType::Required,
                      "mzmq",
                      "server",
                      false,
                      "string",
                      "The default server for milkzmq.  The default default is localhost.  This will be overridden "
                      "by an image specific server specified in a key." );

    configurator.add( "mzmq.port",
                      mzmqPortShort,
                      "mzmq.port",
                      mx::app::argType::Required,
                      "mzmq",
                      "port",
                      false,
                      "int",
                      "The default port for milkzmq.  The default default is 5556.  This will be overridden by an "
                      "image specific port specified in a key." );

    configurator.add( "log.appname",
                      "",
                      "log.appname",
                      mx::app::argType::Required,
                      "log",
                      "appname",
                      false,
                      "bool",
                      "Set true/false to include/exclude called-name in log prefixes." );

    configurator.add( "no-log-appname",
                      "",
                      "no-log-appname",
                      mx::app::argType::True,
                      "log",
                      "no-appname",
                      false,
                      "bool",
                      "Disable called-name in log prefixes." );
}

void rtimvBase::loadBaseConfig( startupConfig &settings, mx::app::appConfigurator &configurator )
{
    settings = startupConfig{};

    configurator( settings.m_imageKeys[0], "image.key" );
    configurator( settings.m_imageKeys[1], "dark.key" );
    configurator( settings.m_imageKeys[2], "mask.key" );
    configurator( settings.m_imageKeys[3], "satMask.key" );

    if( configurator.nonOptions.size() > 0 )
    {
        settings.m_imageKeys[0] = configurator.nonOptions[0];
    }
    if( configurator.nonOptions.size() > 1 )
    {
        settings.m_imageKeys[1] = configurator.nonOptions[1];
    }
    if( configurator.nonOptions.size() > 2 )
    {
        settings.m_imageKeys[2] = configurator.nonOptions[2];
    }
    if( configurator.nonOptions.size() > 3 )
    {
        settings.m_imageKeys[3] = configurator.nonOptions[3];
    }

    if( configurator.isSet( "mzmq.always" ) )
    {
        settings.m_mzmqAlways = configBoolOption( configurator, "mzmq.always" );
        settings.m_mzmqAlwaysSet = true;
    }

    if( configurator.isSet( "mzmq.server" ) )
    {
        configurator( settings.m_mzmqServer, "mzmq.server" );
        settings.m_mzmqServerSet = true;
    }

    if( configurator.isSet( "mzmq.port" ) )
    {
        configurator( settings.m_mzmqPort, "mzmq.port" );
        settings.m_mzmqPortSet = true;
    }

    float fps = -999;
    configurator( fps, "update.fps" );
    if( fps > 0 )
    {
        settings.m_updateTimeout = std::round( 1000. / fps );
        settings.m_updateTimeoutSet = true;
    }

    if( configurator.isSet( "update.timeout" ) )
    {
        configurator( settings.m_updateTimeout, "update.timeout" );
        settings.m_updateTimeoutSet = true;
    }

    if( configurator.isSet( "update.cubeFPS" ) )
    {
        configurator( settings.m_updateCubeFPS, "update.cubeFPS" );
        settings.m_updateCubeFPSSet = true;
    }

    if( configurator.isSet( "colorbar" ) )
    {
        configurator( settings.m_colorbarName, "colorbar" );
        std::transform( settings.m_colorbarName.begin(),
                        settings.m_colorbarName.end(),
                        settings.m_colorbarName.begin(),
                        []( unsigned char c ) { return static_cast<char>( std::tolower( c ) ); } );

        rtimv::colorbar cb;
        if( !rtimv::colorbarFromString( cb, settings.m_colorbarName ) )
        {
            throw std::runtime_error( "rtimv: invalid colorbar '" + settings.m_colorbarName + "'" );
        }

        settings.m_colorbarSet = true;
    }

    if( configurator.isSet( "autoscale" ) )
    {
        settings.m_autoscale = configBoolOption( configurator, "autoscale" );
        settings.m_autoscaleSet = true;
    }

    settings.m_scaleLimits = rtimv::loadScaleLimitsConfig( configurator );

    if( configurator.isSet( "darksub" ) )
    {
        settings.m_darkSub = configBoolOption( configurator, "darksub" );
        settings.m_darkSubSet = true;
    }

    if( configurator.isSet( "mask" ) )
    {
        configurator( settings.m_mask, "mask" );
        settings.m_maskSet = true;
    }

    if( configurator.isSet( "satLevel" ) )
    {
        configurator( settings.m_satLevel, "satLevel" );
        settings.m_satLevelSet = true;
    }

    if( configurator.isSet( "masksat" ) )
    {
        settings.m_maskSat = configBoolOption( configurator, "masksat" );
        settings.m_maskSatSet = true;
    }

    if( configurator.isSet( "stats.global" ) )
    {
        configurator( settings.m_globalStats, "stats.global" );
        settings.m_globalStatsSet = true;
    }

    if( configurator.isSet( "stats.mask" ) )
    {
        configurator( settings.m_globalStatsUseMask, "stats.mask" );
        settings.m_globalStatsUseMaskSet = true;
    }

    if( configurator.isSet( "log.appname" ) )
    {
        configurator( settings.m_logAppName, "log.appname" );
        settings.m_logAppNameSet = true;
    }

    if( configurator.isSet( "no-log-appname" ) )
    {
        bool noLogAppName = false;
        configurator( noLogAppName, "no-log-appname" );
        if( noLogAppName )
        {
            settings.m_logAppName = false;
            settings.m_logAppNameSet = true;
        }
    }
}

void rtimvBase::appendBaseConfigArgs( std::vector<std::string> &argv, const startupConfig &settings )
{
    auto appendOption = [&]( const std::string &name, const std::string &value )
    {
        argv.push_back( "--" + name );
        argv.push_back( value );
    };

    if( !settings.m_imageKeys[0].empty() )
    {
        appendOption( "image.key", settings.m_imageKeys[0] );
    }
    if( !settings.m_imageKeys[1].empty() )
    {
        appendOption( "dark.key", settings.m_imageKeys[1] );
    }
    if( !settings.m_imageKeys[2].empty() )
    {
        appendOption( "mask.key", settings.m_imageKeys[2] );
    }
    if( !settings.m_imageKeys[3].empty() )
    {
        appendOption( "satMask.key", settings.m_imageKeys[3] );
    }

    if( settings.m_updateTimeoutSet )
    {
        appendOption( "update.timeout", std::to_string( settings.m_updateTimeout ) );
    }

    if( settings.m_updateCubeFPSSet )
    {
        appendOption( "update.cubeFPS", std::to_string( settings.m_updateCubeFPS ) );
    }

    if( settings.m_colorbarSet )
    {
        appendOption( "colorbar", settings.m_colorbarName );
    }

    if( settings.m_autoscaleSet )
    {
        argv.push_back( settings.m_autoscale ? "--autoscale" : "--autoscale=false" );
    }

    rtimv::appendScaleLimitsArgs( argv, settings.m_scaleLimits );

    if( settings.m_darkSubSet )
    {
        argv.push_back( settings.m_darkSub ? "--darksub" : "--darksub=false" );
    }

    if( settings.m_maskSet )
    {
        argv.push_back( settings.m_mask ? "--mask=true" : "--mask=false" );
    }

    if( settings.m_satLevelSet )
    {
        appendOption( "satLevel", std::to_string( settings.m_satLevel ) );
    }

    if( settings.m_maskSatSet )
    {
        argv.push_back( settings.m_maskSat ? "--masksat" : "--masksat=false" );
    }

    if( settings.m_globalStatsSet )
    {
        argv.push_back( settings.m_globalStats ? "--stats.global=true" : "--stats.global=false" );
    }

    if( settings.m_globalStatsUseMaskSet )
    {
        argv.push_back( settings.m_globalStatsUseMask ? "--stats.mask=true" : "--stats.mask=false" );
    }

    if( settings.m_mzmqAlwaysSet )
    {
        argv.push_back( settings.m_mzmqAlways ? "--mzmq.always" : "--mzmq.always=false" );
    }

    if( settings.m_mzmqServerSet )
    {
        appendOption( "mzmq.server", settings.m_mzmqServer );
    }

    if( settings.m_mzmqPortSet )
    {
        appendOption( "mzmq.port", std::to_string( settings.m_mzmqPort ) );
    }

    if( settings.m_logAppNameSet )
    {
        appendOption( "log.appname", settings.m_logAppName ? "true" : "false" );
    }
}

void rtimvBase::setupConfig()
{
    setupBaseConfig( config );
}

void rtimvBase::loadConfig()
{
    startupConfig settings;
    loadBaseConfig( settings, config );

    m_mzmqAlways = settings.m_mzmqAlwaysSet ? settings.m_mzmqAlways : false;
    m_mzmqServer = settings.m_mzmqServer;
    m_mzmqPort = settings.m_mzmqPort;

    m_calledName = QCoreApplication::applicationName().toStdString();
    if( m_calledName.empty() )
    {
        m_calledName = "rtimv";
    }

    if( settings.m_logAppNameSet )
    {
        m_logAppName = settings.m_logAppName;
    }

    m_imageNames = settings.m_imageKeys;

    processKeys( settings.m_imageKeys );

    if( m_images[0] == nullptr )
    {
        if( doHelp )
        {
            help();

            throw std::runtime_error( "help" );
        }
        else
        {
            throw std::runtime_error(
                "rtimv: No valid image specified so cowardly refusing to start.  Use -h for help." );
        }
    }

    if( settings.m_updateTimeoutSet )
    {
        m_imageTimeout = settings.m_updateTimeout;
    }

    if( settings.m_updateCubeFPSSet )
    {
        m_cubeFPS = settings.m_updateCubeFPS;
    }

    // Now set the actual timeouts
    cubeFPS( m_cubeFPS );

    if( settings.m_colorbarSet )
    {
        if( !rtimv::colorbarFromString( m_colorbar, settings.m_colorbarName ) )
        {
            throw std::runtime_error( "rtimv: invalid colorbar '" + settings.m_colorbarName + "'" );
        }
    }

    if( settings.m_autoscaleSet )
    {
        m_autoScale = settings.m_autoscale;
    }
    m_startupScaleLimits = settings.m_scaleLimits;

    m_subtractDarkSet = settings.m_darkSubSet;
    if( m_subtractDarkSet )
    {
        m_subtractDark = settings.m_darkSub;
    }

    m_applyMaskSet = settings.m_maskSet;
    if( m_applyMaskSet )
    {
        m_applyMask = settings.m_mask;
    }

    float satLevelDefault = m_satLevel;
    if( settings.m_satLevelSet )
    {
        m_satLevel = settings.m_satLevel;
    }

    // If we set a sat level or mask, apply it
    if( m_satLevel != satLevelDefault || !settings.m_imageKeys[3].empty() )
    {
        m_applySatMask = true;
    }

    // except turn it off if requested
    m_applySatMaskSet = settings.m_maskSatSet;
    if( m_applySatMaskSet )
    {
        m_applySatMask = settings.m_maskSat;
    }

    if( settings.m_globalStatsSet || settings.m_globalStatsUseMaskSet )
    { // mutex scope
        std::lock_guard<std::mutex> changeLock( m_changingImData );
        mtxL_globalStats( settings.m_globalStats, settings.m_globalStatsUseMask );
    }
}

void rtimvBase::processKeys( const std::vector<std::string> &shkeys )
{
    m_images.resize( rtimv::imageState::sourceCount, nullptr );
    m_imageNames.resize( rtimv::imageState::sourceCount );
    std::array<rtimv::imageSource, rtimv::imageState::sourceCount> sources;

    for( size_t i = 0; i < m_images.size(); ++i )
    {
        if( shkeys.size() > i )
        {
            m_imageNames[i] = shkeys[i];
            sources[i].m_key = shkeys[i];

            if( shkeys[i] != "" )
            {
                // safely accept several different common fits extensions
                bool isFits = false;
                if( shkeys[i].size() > 4 )
                {
                    if( shkeys[i].rfind( ".fit" ) == shkeys[i].size() - 4 ||
                        shkeys[i].rfind( ".FIT" ) == shkeys[i].size() - 4 )
                    {
                        isFits = true;
                    }
                }
                if( shkeys[i].size() > 5 && !isFits )
                {
                    if( shkeys[i].rfind( ".fits" ) == shkeys[i].size() - 5 ||
                        shkeys[i].rfind( ".FITS" ) == shkeys[i].size() - 5 )
                    {
                        isFits = true;
                    }
                }

                bool isDirectory = false;

                if( !isFits )
                {
                    if( shkeys[i][shkeys[i].size() - 1] == '/' )
                    {
                        isDirectory = true;
                    }
                }

                if( isFits )
                {
                    std::error_code error;
                    sources[i].m_fitsPath = std::filesystem::absolute( shkeys[i], error ).string();
                    fitsImage *fi = new fitsImage( &m_rawMutex );
                    m_images[i] = (rtimvImage *)fi;
                }
                else if( isDirectory )
                {
                    fitsDirectory *fd = new fitsDirectory( &m_rawMutex );
                    m_images[i] = (rtimvImage *)fd;
                }
                else if( shkeys[i].find( '@' ) != std::string::npos || shkeys[i].find( ':' ) != std::string::npos ||
                         m_mzmqAlways == true )
                {
#ifdef RTIMV_MZMQ_ENABLED
                    mzmqImage *mi = new mzmqImage( &m_rawMutex );

                    // change defaults
                    if( m_mzmqServer != "" )
                    {
                        mi->imageServer( m_mzmqServer );
                    }

                    if( m_mzmqPort != 0 )
                    {
                        mi->imagePort( m_mzmqPort );
                    }

                    m_images[i] = (rtimvImage *)mi;
#else
                    qFatal( "milkzmq support is not available in this build (libzmq not found)." );
#endif
                }
                else
                {
                    // clang-format off
                    #ifdef MXLIB_MILK
                        // If we get here we try to interpret as an ImageStreamIO image
                        shmimImage *si = new shmimImage( &m_rawMutex );
                        m_images[i] = (rtimvImage *)si;
                    #else
                        qFatal( "Unrecognized image key format" );
                    #endif
                    // clang-format on
                }

                m_images[i]->imageKey( shkeys[i] ); // Set the key
            }
        }
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageStateMutex );
        m_imageState.m_sources = std::move( sources );
        m_imageState.m_cube.m_planeCount = 0;
        m_imageState.m_cube.m_plane = 0;
    }

    // Turn on features if images exist:
    if( m_images[1] != nullptr && !m_subtractDarkSet )
    {
        m_subtractDark = true;
    }

    if( m_images[2] != nullptr && !m_applyMaskSet )
    {
        m_applyMask = true;
    }

    if( m_images[3] != nullptr && !m_applySatMaskSet )
    {
        m_applySatMask = true;
    }
}

void rtimvBase::startup()
{
    m_foundation->m_imageTimer.start( m_imageTimeout );
}

void rtimvBase::onConnect()
{
    m_connected = true;
}

bool rtimvBase::connected()
{
    return m_connected;
}

std::string rtimvBase::logImage0() const
{
    if( m_imageNames.size() > 0 && !m_imageNames[0].empty() )
    {
        return m_imageNames[0];
    }

    return "";
}

std::string rtimvBase::formatBaseLogMessage( std::string_view message ) const
{
    rtimv::logContext ctx;
    ctx.calledName = m_calledName;
    ctx.image0 = logImage0();
    ctx.includeAppName = m_logAppName;
    ctx.includeClient = false;

    return rtimv::formatLogMessage( ctx, message );
}

bool rtimvBase::imageValid()
{
    return imageValid( 0 );
}

bool rtimvBase::imageValid( size_t n )
{
    if( n >= m_images.size() )
    {
        return false;
    }

    if( m_images[n] == nullptr )
    {
        return false;
    }

    return m_images[n]->valid();
}

double rtimvBase::imageTime()
{
    return imageTime( 0 );
}

double rtimvBase::imageTime( size_t n )
{
    if( !imageValid( n ) )
    {
        return 0;
    }

    return m_images[n]->imageTime();
}

double rtimvBase::fpsEst()
{
    return fpsEst( 0 );
}

double rtimvBase::fpsEst( size_t n )
{
    if( !imageValid( n ) )
    {
        return 0;
    }

    return m_images[n]->fpsEst();
}

std::string rtimvBase::imageName( size_t n )
{
    if( n >= m_imageNames.size() )
    {
        return std::string();
    }

    return m_imageNames[n];
}

rtimv::imageState rtimvBase::imageState() const
{
    std::lock_guard<std::mutex> lock( m_imageStateMutex );
    auto state = m_imageState;
    if( state.m_cube.m_planeCount <= 1 )
    {
        state.m_cube.m_playbackFPS = 0;
    }
    return state;
}

uint32_t rtimvBase::imageNo( size_t n )
{
    if( !imageValid( n ) )
    {
        return 0;
    }

    return m_images[n]->imageNo();
}

std::vector<std::string> rtimvBase::info( size_t n )
{
    if( !imageValid( n ) )
    {
        return std::vector<std::string>();
    }

    return m_images[n]->info();
}

size_t rtimvBase::bytesPerPixel( size_t n )
{
    if( !imageValid( n ) )
    {
        return 0;
    }

    return m_images[n]->bytesPerPixel();
}

void rtimvBase::mtxL_setImsize( uint32_t x, uint32_t y, uint32_t z, const uniqueLockT &lock )
{
    assert( lock.owns_lock() );

    // Always have at least one pixel
    if( x == 0 )
    {
        x = 1;
    }

    if( y == 0 )
    {
        y = 1;
    }

    if( z == 0 )
    {
        z = 1;
    }

    m_nz = z;
    m_foundation->emit_nzUpdated( m_nz );

    if( m_nx != x || m_ny != y || m_calDataRaw == nullptr || m_qim == nullptr )
    {
        m_nx = x;
        m_ny = y;

        if( m_calDataRaw != nullptr )
        {
            delete[] m_calDataRaw;
            m_calDataRaw = nullptr;
        }

        if( m_satData != nullptr )
        {
            delete[] m_satData;
            m_satData = nullptr;
        }

        m_calDataRaw = new float[m_nx * m_ny];
        m_calData = m_calDataRaw;
        m_satData = new uint8_t[m_nx * m_ny];

        if( m_qim != nullptr )
        {
            delete m_qim;
            m_qim = nullptr;
        }

        m_qim = new QImage( m_nx, m_ny, QImage::Format_Indexed8 );

        mtxL_load_colorbar( m_colorbar, false, lock ); // have to load into newly created image

        mtxL_postSetImsize( lock );
    }
}

uint32_t rtimvBase::nx()
{
    return m_nx;
}

uint32_t rtimvBase::ny()
{
    return m_ny;
}

uint32_t rtimvBase::nz()
{
    return m_nz;
}

void rtimvBase::setCurrImageTimeout()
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
    }

    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageStateMutex );
        m_imageState.m_cube.m_playbackFPS = m_cubeFPS * m_cubeFPSMult;
    }
    m_foundation->emit_cubeFPSUpdated( m_cubeFPS, m_desiredCubeFPS );

    if( currImageTimeout == m_currImageTimeout ) // Don't interrupt if not needed
    {
        return;
    }

    m_currImageTimeout = currImageTimeout;

    m_foundation->m_imageTimer.stop();

    for( size_t i = 0; i < m_images.size(); ++i )
    {
        if( m_images[i] != nullptr )
        {
            m_images[i]->timeout( m_currImageTimeout ); // just for fps calculations
        }
    }

    m_foundation->m_imageTimer.start( m_currImageTimeout );
}

void rtimvBase::imageTimeout( int to )
{
    m_imageTimeout = to;

    setCurrImageTimeout();
}

int rtimvBase::imageTimeout()
{
    return m_imageTimeout;
}

int rtimvBase::currImageTimeout()
{
    return m_currImageTimeout;
}

void rtimvBase::cubeMode( bool cm )
{
    m_cubeMode = cm;

    setCurrImageTimeout();

    m_foundation->emit_cubeModeUpdated( m_cubeMode );
}

void rtimvBase::cubeFPS( float fps )
{
    if( fps < 0 )
    {
        fps = 0;
    }
    m_desiredCubeFPS = fps;
    setCurrImageTimeout();

    m_foundation->emit_cubeFPSUpdated( m_cubeFPS, m_desiredCubeFPS );
}

void rtimvBase::cubeFPSMult( float mult )
{
    m_cubeFPSMult = mult;
    setCurrImageTimeout();
    m_foundation->emit_cubeFPSMultUpdated( m_cubeFPSMult );
}

void rtimvBase::cubeDir( int dir )
{
    { // mutex scope
        std::lock_guard<std::mutex> lock( m_imageStateMutex );
        m_cubeDir = dir;
        m_imageState.m_cube.m_direction = dir;
    }
    m_foundation->emit_cubeDirUpdated( dir );
}

int rtimvBase::cubeDir()
{
    return m_cubeDir;
}

void rtimvBase::cubeFrame( uint32_t fno )
{
    if( m_images[0] != nullptr )
    {
        m_images[0]->imageNo( fno );
    }
}

void rtimvBase::cubeFrameDelta( int32_t dfno )
{
    if( m_images[0] != nullptr )
    {
        m_images[0]->deltaImageNo( dfno );
    }
}

void rtimvBase::updateImages()
{
    int doupdate = RTIMVIMAGE_NOUPDATE;
    int supportUpdate = RTIMVIMAGE_NOUPDATE;

    if( m_images[0] != nullptr )
    {
        doupdate = m_images[0]->update();
    }

    for( size_t i = 1; i < m_images.size(); ++i )
    {
        if( m_images[i] != nullptr )
        {
            int sU = m_images[i]->update();
            if( sU > supportUpdate ) // Do an update if any support image needs an update
            {
                supportUpdate = sU;
            }
        }
    }

    ///\todo onConnect may need to wait a sec to let things settle.
    if( doupdate >= RTIMVIMAGE_IMUPDATE || supportUpdate >= RTIMVIMAGE_IMUPDATE )
    {
        mtxUL_changeImdata();

        if( doupdate >= RTIMVIMAGE_IMUPDATE && m_images[0]->nz() > 1 )
        {
            updateCubeFrame();
        }

        if( !m_connected && doupdate >= RTIMVIMAGE_IMUPDATE ) // this will only trigger onConnect on the main image
        {
            if( m_images[0]->nz() > 1 )
            {
                cubeMode( m_images[0]->defaultCubeMode() );
            }

            onConnect();
        }
    }

    mtxUL_checkGlobalStats();

    if( !m_connected )
    {
        updateNC();
        return;
    }

    if( doupdate == RTIMVIMAGE_FPSUPDATE )
    {
        updateFPS();
    }

    if( doupdate == RTIMVIMAGE_AGEUPDATE )
    {
        updateAge();
    }
}

void rtimvBase::updateCube()
{
    if( m_images[0] != nullptr )
    {
        if( m_cubeDir >= 0 )
        {
            m_images[0]->incImageNo();
        }
        else
        {
            m_images[0]->decImageNo();
        }
    }
}

void rtimvBase::updateCubeFrame()
{
    m_foundation->emit_cubeFrameUpdated( m_images[0]->imageNo() );
}

void rtimvBase::subtractDark( bool sd )
{
    if( sd != m_subtractDark )
    {
        m_subtractDark = sd;
        mtxUL_changeImdata(); // Recompute calibrated/filtered data after calibration changes.
    }
}

bool rtimvBase::subtractDark()
{
    return m_subtractDark;
}

void rtimvBase::applyMask( bool amsk )
{
    if( amsk != m_applyMask )
    {
        m_applyMask = amsk;
        mtxUL_changeImdata(); // Recompute calibrated/filtered data after calibration changes.
    }
}

bool rtimvBase::applyMask()
{
    return m_applyMask;
}

void rtimvBase::applySatMask( bool asmsk )
{
    if( asmsk != m_applySatMask )
    {
        m_applySatMask = asmsk;
        mtxUL_recolor(); // Saturation-mask display is a recolor-only change.
    }
}

bool rtimvBase::applySatMask()
{
    return m_applySatMask;
}

// Filter setting changes are applied immediately to the current frame.
void rtimvBase::hpFilter( rtimv::hpFilter filter )
{
    if( filter != m_hpFilter )
    {
        m_hpFilter = filter;
        mtxUL_changeImdata( false );
    }
}

rtimv::hpFilter rtimvBase::hpFilter()
{
    return m_hpFilter;
}

void rtimvBase::hpfFW( float fw )
{
    if( fw < 0 )
    {
        fw = 0;
    }

    if( fw != m_hpfFW )
    {
        m_hpfFW = fw;
        mtxUL_changeImdata( false );
    }
}

float rtimvBase::hpfFW()
{
    return m_hpfFW;
}

void rtimvBase::applyHPFilter( bool apply )
{
    if( apply != m_applyHPFilter )
    {
        m_applyHPFilter = apply;
        mtxUL_changeImdata( false );
    }
}

bool rtimvBase::applyHPFilter()
{
    return m_applyHPFilter;
}

void rtimvBase::lpFilter( rtimv::lpFilter filter )
{
    if( filter != m_lpFilter )
    {
        m_lpFilter = filter;
        mtxUL_changeImdata( false );
    }
}

rtimv::lpFilter rtimvBase::lpFilter()
{
    return m_lpFilter;
}

void rtimvBase::lpfFW( float fw )
{
    if( fw < 0 )
    {
        fw = 0;
    }

    if( fw != m_lpfFW )
    {
        m_lpfFW = fw;
        mtxUL_changeImdata( false );
    }
}

float rtimvBase::lpfFW()
{
    return m_lpfFW;
}

void rtimvBase::applyLPFilter( bool apply )
{
    if( apply != m_applyLPFilter )
    {
        m_applyLPFilter = apply;
        mtxUL_changeImdata( false );
    }
}

bool rtimvBase::applyLPFilter()
{
    return m_applyLPFilter;
}

void rtimvBase::applyMTF( bool apply )
{
    if( apply != m_applyMTF )
    {
        m_applyMTF = apply;
        mtxUL_changeImdata( false );
    }
}

bool rtimvBase::applyMTF()
{
    return m_applyMTF;
}

rtimvBase::pixelF rtimvBase::rawPixel()
{
    pixelF _pixel = nullptr;

    if( m_images[0] == nullptr )
    {
        return _pixel; // no valid base image
    }

    if( m_images[0]->valid() )
    {
        _pixel = &pixel_noCal; // default if there is a valid base image.
    }
    else
    {
        return _pixel; // no valid base image
    }

    if( m_subtractDark == true && m_applyMask == false )
    {
        if( m_images[1] == nullptr )
        {
            return _pixel;
        }

        if( m_images[1]->nx() != m_images[0]->nx() || m_images[1]->ny() != m_images[0]->ny() )
        {
            return _pixel;
        }

        if( m_images[0]->valid() && m_images[1]->valid() )
        {
            _pixel = &pixel_subDark;
        }
    }

    if( m_subtractDark == false && m_applyMask == true )
    {
        if( m_images[2] == nullptr )
            return _pixel;

        if( m_images[2]->nx() != m_images[0]->nx() || m_images[2]->ny() != m_images[0]->ny() )
            return _pixel;

        if( m_images[0]->valid() && m_images[2]->valid() )
            _pixel = &pixel_applyMask;
    }

    if( m_subtractDark == true && m_applyMask == true )
    {

        if( m_images[1] == nullptr && m_images[2] == nullptr )
        {
            return _pixel;
        }
        else if( m_images[2] == nullptr )
        {
            if( m_images[1]->nx() != m_images[0]->nx() || m_images[1]->ny() != m_images[0]->ny() )
            {
                return _pixel;
            }

            if( m_images[1]->valid() )
            {
                _pixel = &pixel_subDark;
            }
        }
        else if( m_images[1] == nullptr )
        {
            if( m_images[2]->nx() != m_images[0]->nx() || m_images[2]->ny() != m_images[0]->ny() )
            {
                return _pixel;
            }

            if( m_images[2]->valid() )
            {
                _pixel = &pixel_applyMask;
            }
        }
        else
        {
            if( m_images[1]->nx() != m_images[0]->nx() || m_images[1]->ny() != m_images[0]->ny() )
            {
                return _pixel;
            }
            if( m_images[2]->nx() != m_images[0]->nx() || m_images[2]->ny() != m_images[0]->ny() )
            {
                return _pixel;
            }
            if( m_images[1]->valid() && m_images[2]->valid() )
            {
                _pixel = &pixel_subDarkApplyMask;
            }
        }
    }

    return _pixel;
}

float rtimvBase::pixel_noCal( rtimvBase *imv, size_t idx )
{
    return imv->m_images[0]->pixel( idx );
}

float rtimvBase::pixel_subDark( rtimvBase *imv, size_t idx )
{
    return imv->m_images[0]->pixel( idx ) - imv->m_images[1]->pixel( idx );
}

float rtimvBase::pixel_applyMask( rtimvBase *imv, size_t idx )
{
    return imv->m_images[0]->pixel( idx ) * imv->m_images[2]->pixel( idx );
}

float rtimvBase::pixel_subDarkApplyMask( rtimvBase *imv, size_t idx )
{
    return ( imv->m_images[0]->pixel( idx ) - imv->m_images[1]->pixel( idx ) ) * imv->m_images[2]->pixel( idx );
}

float rtimvBase::calPixel( uint32_t x, uint32_t y )
{
    return m_calData[y * m_nx + x];
}

void rtimvBase::requestPixelValue( uint32_t x, uint32_t y )
{
    if( m_foundation == nullptr )
    {
        return;
    }

    if( m_nx == 0 || m_ny == 0 || m_calData == nullptr || x >= m_nx || y >= m_ny )
    {
        m_foundation->emit_pixelValueUpdated( x, y, 0, false );
        return;
    }

    m_foundation->emit_pixelValueUpdated( x, y, calPixel( x, y ), true );
}

uint8_t rtimvBase::satPixel( uint32_t x, uint32_t y )
{
    return m_satData[y * m_nx + x];
}

void rtimvBase::mtxL_load_colorbarImpl( rtimv::colorbar cb )
{
    if( !m_qim )
    {
        return;
    }

    m_colorbar = cb;
    switch( cb )
    {
    case rtimv::colorbar::jet:
        m_minColor = 0;
        m_maxColor = load_colorbar_jet( m_qim );
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        warning_color = QColor( "white" );
        break;
    case rtimv::colorbar::hot:
        m_minColor = 0;
        m_maxColor = load_colorbar_hot( m_qim );
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        warning_color = QColor( "cyan" );
        break;
    case rtimv::colorbar::heat:
        m_minColor = 0;
        m_maxColor = load_colorbar_heat( m_qim );
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        warning_color = QColor( "cyan" );
        break;
    case rtimv::colorbar::bb:
        m_minColor = 0;
        m_maxColor = load_colorbar_bb( m_qim );
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        warning_color = QColor( "cyan" );
        break;
    case rtimv::colorbar::bone:
        m_minColor = 0;
        m_maxColor = load_colorbar_bone( m_qim );
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        warning_color = QColor( "red" );
        break;
    case rtimv::colorbar::red:
        m_minColor = 0;
        m_maxColor = 253;
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        for( int i = m_minColor; i <= m_maxColor; i++ )
        {
            int c = ( ( (float)i ) / 253. * 255. ) + 0.5;
            m_qim->setColor( i, qRgb( c, 0, 0 ) );
        }
        m_qim->setColor( 254, qRgb( 0, 0, 0 ) );
        m_qim->setColor( 255, qRgb( 0, 255, 0 ) );
        warning_color = QColor( "red" );
        break;
    case rtimv::colorbar::green:
        m_minColor = 0;
        m_maxColor = 253;
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        for( int i = m_minColor; i <= m_maxColor; i++ )
        {
            int c = ( ( (float)i ) / 253. * 255. ) + 0.5;
            m_qim->setColor( i, qRgb( 0, c, 0 ) );
        }
        m_qim->setColor( 254, qRgb( 0, 0, 0 ) );
        m_qim->setColor( 255, qRgb( 255, 0, 0 ) );
        warning_color = QColor( "red" );
        break;
    case rtimv::colorbar::blue:
        m_minColor = 0;
        m_maxColor = 253;
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        for( int i = m_minColor; i <= m_maxColor; i++ )
        {
            int c = ( ( (float)i ) / 253. * 255. ) + 0.5;
            m_qim->setColor( i, qRgb( 0, 0, c ) );
        }
        m_qim->setColor( 254, qRgb( 0, 0, 0 ) );
        m_qim->setColor( 255, qRgb( 255, 0, 0 ) );
        warning_color = QColor( "red" );
        break;
    default:
        m_colorbar = rtimv::colorbar::grey;
        m_minColor = 0;
        m_maxColor = 253;
        m_maskColor = m_maxColor + 1;
        m_satColor = m_maxColor + 2;
        m_nanColor = m_maskColor;
        for( int i = m_minColor; i <= m_maxColor; i++ )
        {
            int c = ( ( (float)i ) / 253. * 255. ) + 0.5;
            m_qim->setColor( i, qRgb( c, c, c ) );
        }
        m_qim->setColor( 254, qRgb( 0, 0, 0 ) );
        m_qim->setColor( 255, qRgb( 255, 0, 0 ) );

        warning_color = QColor( "red" );
        break;
    }

    m_lightness.resize( 256 );

    for( int n = 0; n < 256; ++n )
    {
        m_lightness[n] = QColor( m_qim->color( n ) ).lightness();
    }
}

void rtimvBase::mtxL_load_colorbar( rtimv::colorbar cb, bool update, const uniqueLockT &lock )
{
    assert( lock.owns_lock() );

    mtxL_load_colorbarImpl( cb );

    if( update )
    {
        mtxL_recolorImpl();
        mtxL_postRecolor( lock );
    }
}

void rtimvBase::mtxL_load_colorbar( rtimv::colorbar cb, bool update, const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    mtxL_load_colorbarImpl( cb );

    if( update )
    {
        mtxL_recolorImpl();
        mtxL_postRecolor( lock );
    }
}

void rtimvBase::mtxUL_load_colorbar( rtimv::colorbar cb, bool update )
{
    sharedLockT lock( m_calMutex );

    mtxL_load_colorbar( cb, update, lock );
}

rtimv::colorbar rtimvBase::colorbar()
{
    return m_colorbar;
}

void rtimvBase::mtxUL_colormode( rtimv::colormode m )
{
    sharedLockT lock( m_calMutex );

    mtxL_colormode( m, lock );
}

void rtimvBase::mtxL_colormode( rtimv::colormode m, const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    if( m == rtimv::colormode::minmaxbox )
    {
        mtxL_updateColorBoxScale();
    }
    else if( m == rtimv::colormode::user )
    {
        m_autoScale = false;
    }

    m_colormode = m;
    mtxL_recolorImpl();

    RTIMV_DEBUG_BREADCRUMB

    mtxL_postRecolor( lock );

    RTIMV_DEBUG_BREADCRUMB

    mtxL_postColormode( m, lock );

    RTIMV_DEBUG_BREADCRUMB
}

rtimv::colormode rtimvBase::colormode()
{
    return m_colormode;
}

void rtimvBase::colorBox_i0( int64_t i0 )
{
    m_colorBox_i0 = i0;
}

int64_t rtimvBase::colorBox_i0()
{
    return m_colorBox_i0;
}

void rtimvBase::colorBox_j0( int64_t j0 )
{
    m_colorBox_j0 = j0;
}

int64_t rtimvBase::colorBox_j0()
{
    return m_colorBox_j0;
}

void rtimvBase::colorBox_j1( int64_t j1 )
{
    m_colorBox_j1 = j1;
}

void rtimvBase::colorBox_i1( int64_t i1 )
{
    m_colorBox_i1 = i1;
}

int64_t rtimvBase::colorBox_i1()
{
    return m_colorBox_i1;
}

int64_t rtimvBase::colorBox_j1()
{
    return m_colorBox_j1;
}

float rtimvBase::colorBox_min()
{
    return m_colorBox_min;
}

float rtimvBase::colorBox_max()
{
    return m_colorBox_max;
}

void rtimvBase::requestColorBoxValues()
{
    sharedLockT lock( m_calMutex );
    if( m_calData == nullptr )
    {
        return;
    }

    mtxL_colormode( rtimv::colormode::minmaxbox, lock );

    if( m_foundation == nullptr )
    {
        return;
    }

    const auto i0 = m_colorBox_i0;
    const auto i1 = m_colorBox_i1;
    const auto j0 = m_colorBox_j0;
    const auto j1 = m_colorBox_j1;
    const auto min = m_colorBox_min;
    const auto max = m_colorBox_max;
    lock.unlock();
    m_foundation->emit_colorBoxUpdated( i0, i1, j0, j1, min, max, true );
}

void rtimvBase::statsBox( bool sb )
{
    m_statsBox = sb;

    if( !m_statsBox )
    {
        m_statsBox_min = 0;
        m_statsBox_max = 0;
        m_statsBox_mean = 0;
        m_statsBox_median = 0;
    }
}

bool rtimvBase::statsBox()
{
    return m_statsBox;
}

void rtimvBase::statsBox_i0( int64_t i0 )
{
    m_statsBox_i0 = i0;
}

int64_t rtimvBase::statsBox_i0()
{
    return m_statsBox_i0;
}

void rtimvBase::statsBox_j0( int64_t j0 )
{
    m_statsBox_j0 = j0;
}

int64_t rtimvBase::statsBox_j0()
{
    return m_statsBox_j0;
}

void rtimvBase::statsBox_i1( int64_t i1 )
{
    m_statsBox_i1 = i1;
}

int64_t rtimvBase::statsBox_i1()
{
    return m_statsBox_i1;
}

void rtimvBase::statsBox_j1( int64_t j1 )
{
    m_statsBox_j1 = j1;
}

int64_t rtimvBase::statsBox_j1()
{
    return m_statsBox_j1;
}

float rtimvBase::statsBox_min()
{
    return m_statsBox_min;
}

float rtimvBase::statsBox_max()
{
    return m_statsBox_max;
}

float rtimvBase::statsBox_mean()
{
    return m_statsBox_mean;
}

float rtimvBase::statsBox_median()
{
    return m_statsBox_median;
}

void rtimvBase::mtxUL_calcStatsBox()
{
    sharedLockT lock( m_calMutex );

    mtxL_calcStatsBox( lock );
}

void rtimvBase::requestStatsBoxValues()
{
    mtxUL_calcStatsBox();

    if( m_foundation == nullptr )
    {
        return;
    }

    m_foundation->emit_statsBoxUpdated( m_statsBox_i0,
                                        m_statsBox_i1,
                                        m_statsBox_j0,
                                        m_statsBox_j1,
                                        m_statsBox_min,
                                        m_statsBox_max,
                                        m_statsBox_mean,
                                        m_statsBox_median,
                                        true );
}

void rtimvBase::mtxL_calcStatsBox( const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    if( !m_statsBox )
    {
        return;
    }

    if( m_nx < 2 || m_ny < 2 || m_calData == nullptr )
    {
        m_statsBox_min = 0;
        m_statsBox_max = 0;
        m_statsBox_mean = 0;
        m_statsBox_median = 0;
        return;
    }

    normalizeStatsBox();

    m_statsBox_min = std::numeric_limits<float>::max();
    m_statsBox_max = -std::numeric_limits<float>::max();
    double mean = 0;
    size_t nn = 0;

    m_statsBox_medWork.clear();
    m_statsBox_medWork.reserve( ( m_statsBox_i1 - m_statsBox_i0 + 1 ) * ( m_statsBox_j1 - m_statsBox_j0 + 1 ) );

    for( int64_t j = m_statsBox_j0; j <= m_statsBox_j1; ++j )
    {
        for( int64_t i = m_statsBox_i0; i <= m_statsBox_i1; ++i )
        {
            float imval = calPixel( i, j );

            if( !std::isfinite( imval ) )
            {
                continue;
            }

            m_statsBox_medWork.push_back( imval );

            mean += imval;
            ++nn;

            if( imval < m_statsBox_min )
            {
                m_statsBox_min = imval;
            }
            if( imval > m_statsBox_max )
            {
                m_statsBox_max = imval;
            }
        }
    }

    if( nn == 0 )
    {
        m_statsBox_min = 0;
        m_statsBox_max = 0;
        m_statsBox_mean = 0;
        m_statsBox_median = 0;
        return;
    }

    m_statsBox_mean = mean / nn;
    m_statsBox_median = mx::math::vectorMedianInPlace( m_statsBox_medWork );
}

void rtimvBase::mtxUL_globalStats( bool enabled, bool useMask )
{
    { // mutex scope
        std::lock_guard<std::mutex> changeLock( m_changingImData );
        mtxL_globalStats( enabled, useMask );
    }

    if( enabled )
    {
        mtxUL_changeImdata();
        mtxUL_checkGlobalStats();
    }

    m_foundation->emit_globalStatsUpdated();
}

void rtimvBase::mtxL_globalStats( bool enabled, bool useMask )
{
    std::lock_guard<std::mutex> resultLock( m_globalStatsMutex );
    m_globalStats = {};
    m_globalStats.m_enabled = enabled;
    m_globalStats.m_useMask = useMask;
    m_globalStatsRefresh = enabled;
}

rtimv::globalStatsState rtimvBase::globalStats()
{
    std::lock_guard<std::mutex> lock( m_globalStatsMutex );
    return m_globalStats;
}

bool rtimvBase::globalStatsRequested()
{
    return globalStats().m_enabled;
}

bool rtimvBase::globalStatsUseMaskRequested()
{
    return globalStats().m_useMask;
}

bool rtimvBase::globalStatsPending()
{
    return false;
}

rtimv::globalStatsStatus rtimvBase::mtxL_globalStatsInputStatus()
{
    if( !imageValid( 0 ) || m_nx == 0 || m_ny == 0 || m_calData == nullptr )
    {
        return rtimv::globalStatsStatus::noImage;
    }
    if( m_images[0]->nx() != m_nx || m_images[0]->ny() != m_ny )
    {
        return rtimv::globalStatsStatus::sizeMismatch;
    }
    if( !globalStats().m_useMask )
    {
        return rtimv::globalStatsStatus::valid;
    }
    if( !imageValid( 2 ) )
    {
        return rtimv::globalStatsStatus::noMask;
    }
    if( m_images[2]->nx() != m_nx || m_images[2]->ny() != m_ny )
    {
        return rtimv::globalStatsStatus::sizeMismatch;
    }
    return rtimv::globalStatsStatus::valid;
}

void rtimvBase::mtxL_snapshotGlobalStats()
{
    m_globalStatsInputStatus = mtxL_globalStatsInputStatus();
    m_globalStatsSelection.clear();
    if( m_globalStatsInputStatus != rtimv::globalStatsStatus::valid || !globalStats().m_useMask )
    {
        return;
    }

    const size_t count = static_cast<size_t>( m_nx ) * m_ny;
    m_globalStatsSelection.resize( count );
    for( size_t n = 0; n < count; ++n )
    {
        m_globalStatsSelection[n] = m_images[2]->pixel( n ) == 1.0f;
    }
}

void rtimvBase::mtxL_calcGlobalStats()
{
    rtimv::globalStatsState result;
    result.m_enabled = true;
    result.m_useMask = globalStats().m_useMask;
    result.m_status = m_globalStatsInputStatus;
    m_globalStatsMedWork.clear();

    if( result.m_status == rtimv::globalStatsStatus::valid )
    {
        double sum = 0;
        const size_t count = static_cast<size_t>( m_nx ) * m_ny;
        for( size_t n = 0; n < count; ++n )
        {
            if( ( result.m_useMask && !m_globalStatsSelection[n] ) || !std::isfinite( m_calData[n] ) )
            {
                continue;
            }

            const float value = m_calData[n];
            if( result.m_count == 0 )
            {
                result.m_min = result.m_max = value;
            }
            else
            {
                result.m_min = std::min( result.m_min, value );
                result.m_max = std::max( result.m_max, value );
            }
            sum += value;
            ++result.m_count;
            m_globalStatsMedWork.push_back( value );
        }

        if( result.m_count > 0 )
        {
            result.m_mean = sum / result.m_count;
            result.m_median = mx::math::vectorMedianInPlace( m_globalStatsMedWork );
        }
        else
        {
            result.m_status = rtimv::globalStatsStatus::empty;
        }
    }

    std::lock_guard<std::mutex> resultLock( m_globalStatsMutex );
    m_globalStats = result;
}

void rtimvBase::mtxUL_checkGlobalStats()
{
    bool changed = false;
    bool refresh = false;
    { // mutex scope
        std::unique_lock<std::mutex> changeLock( m_changingImData, std::try_to_lock );
        if( !changeLock.owns_lock() || !globalStats().m_enabled )
        {
            return;
        }

        sharedLockT calLock( m_calMutex );
        std::lock_guard<std::mutex> rawLock( m_rawMutex );
        const auto status = mtxL_globalStatsInputStatus();
        if( status == rtimv::globalStatsStatus::valid )
        {
            refresh = m_globalStatsInputStatus != status || m_globalStatsRefresh;
            m_globalStatsRefresh = refresh;
        }
        else
        {
            m_globalStatsInputStatus = status;
            m_globalStatsSelection.clear();
            std::lock_guard<std::mutex> resultLock( m_globalStatsMutex );
            changed = m_globalStats.m_status != status;
            const bool useMask = m_globalStats.m_useMask;
            m_globalStats = {};
            m_globalStats.m_enabled = true;
            m_globalStats.m_useMask = useMask;
            m_globalStats.m_status = status;
        }
    }

    if( refresh )
    {
        mtxUL_changeImdata();
    }
    else if( changed )
    {
        m_foundation->emit_globalStatsUpdated();
    }
}

void rtimvBase::stretch( rtimv::stretch ct )
{
    m_stretch = ct;
}

rtimv::stretch rtimvBase::stretch()
{
    return m_stretch;
}

void rtimvBase::minScaleData( float md )
{
    m_minScaleData = md;
}

float rtimvBase::minScaleData()
{
    return m_minScaleData;
}

void rtimvBase::maxScaleData( float md )
{
    m_maxScaleData = md;
}

float rtimvBase::maxScaleData()
{
    return m_maxScaleData;
}

void rtimvBase::bias( float b )
{
    float cont = contrast();

    minScaleData( b - 0.5 * cont );
    maxScaleData( b + 0.5 * cont );
}

float rtimvBase::bias()
{
    return 0.5 * ( m_maxScaleData + m_minScaleData );
}

void rtimvBase::bias_rel( float br )
{
    float cont = contrast();

    minScaleData( m_minImageData + br * ( m_maxImageData - m_minImageData ) - 0.5 * cont );
    maxScaleData( m_minImageData + br * ( m_maxImageData - m_minImageData ) + 0.5 * cont );
}

float rtimvBase::bias_rel()
{
    return 0.5 * ( m_maxScaleData + m_minScaleData ) / ( m_maxScaleData - m_minScaleData );
}

void rtimvBase::contrast( float c )
{
    float b = bias();
    minScaleData( b - 0.5 * c );
    maxScaleData( b + 0.5 * c );
}

float rtimvBase::contrast()
{
    return m_maxScaleData - m_minScaleData;
}

float rtimvBase::contrast_rel()
{
    return ( m_maxImageData - m_minImageData ) / ( m_maxScaleData - m_minScaleData );
}

void rtimvBase::contrast_rel( float cr )
{
    float b = bias();
    minScaleData( b - .5 * ( m_maxImageData - m_minImageData ) / cr );
    maxScaleData( b + .5 * ( m_maxImageData - m_minImageData ) / cr );
}

void rtimvBase::mtxUL_autoScale( bool as )
{
    if( as != m_autoScale )
    {
        m_autoScale = as;

        // On a change to true we trigger a re-color
        if( m_autoScale == true )
        {
            // This changes us out of user mode
            if( m_colormode == rtimv::colormode::user )
            {
                m_colormode = rtimv::colormode::minmaxglobal;
            }

            if( m_colormode == rtimv::colormode::minmaxbox )
            {
                mtxUL_reStretch();
            }
            else
            {
                mtxUL_recolor();
            }
        }
    }
}

bool rtimvBase::autoScale()
{
    return m_autoScale;
}

void rtimvBase::mtxUL_reStretch()
{
    if( colormode() == rtimv::colormode::minmaxbox )
    {
        requestColorBoxValues();
        return;
    }

    if( colormode() == rtimv::colormode::user )
    {
        mtxUL_colormode( rtimv::colormode::minmaxglobal );
    }

    if( colormode() == rtimv::colormode::minmaxglobal )
    {
        minScaleData( minImageData() );
        maxScaleData( maxImageData() );
    }
    sharedLockT lock( m_calMutex );
    mtxL_recolor( lock );
}

// Produce a value nominally between 0 and 1, though depending on the range it could be > 1.
#define NORMALIZE_PIXVAL( pixval, mindat, maxdat )                                                                     \
    pixval = ( pixval - mindat ) / ( (float)( maxdat - mindat ) );                                                     \
    if( pixval < 0 )                                                                                                   \
    {                                                                                                                  \
        return 0;                                                                                                      \
    }

// Clamp pixval to <= 1 and scale to the colorbar range
#define SCALE_PIXVAL_RETURN( pixval, mincol, maxcol )                                                                  \
    if( pixval > 1. )                                                                                                  \
    {                                                                                                                  \
        pixval = 1.;                                                                                                   \
    }                                                                                                                  \
                                                                                                                       \
    return mincol + pixval * ( maxcol - mincol ) + 0.5;

int calcPixIndex_linear( float pixval, float mindat, float maxdat, int mincol, int maxcol )
{
    NORMALIZE_PIXVAL( pixval, mindat, maxdat );

    SCALE_PIXVAL_RETURN( pixval, mincol, maxcol );
}

int calcPixIndex_log( float pixval, float mindat, float maxdat, int mincol, int maxcol )
{
    static float a = 1000;
    static float log10_a = log10( a );

    NORMALIZE_PIXVAL( pixval, mindat, maxdat );

    pixval = log10( pixval * a + 1 ) / log10_a;

    SCALE_PIXVAL_RETURN( pixval, mincol, maxcol );
}

int calcPixIndex_pow( float pixval, float mindat, float maxdat, int mincol, int maxcol )
{
    static float a = 1000;

    NORMALIZE_PIXVAL( pixval, mindat, maxdat );

    pixval = ( pow( a, pixval ) ) / a;

    SCALE_PIXVAL_RETURN( pixval, mincol, maxcol );
}

int calcPixIndex_sqrt( float pixval, float mindat, float maxdat, int mincol, int maxcol )
{
    NORMALIZE_PIXVAL( pixval, mindat, maxdat );

    pixval = sqrt( pixval );

    SCALE_PIXVAL_RETURN( pixval, mincol, maxcol );
}

int calcPixIndex_square( float pixval, float mindat, float maxdat, int mincol, int maxcol )
{
    NORMALIZE_PIXVAL( pixval, mindat, maxdat );

    pixval = pixval * pixval;

    SCALE_PIXVAL_RETURN( pixval, mincol, maxcol );
}

const std::vector<uint8_t> &rtimvBase::lightness()
{
    return m_lightness;
}

uint8_t rtimvBase::lightness( size_t n )
{
    if( n > m_lightness.size() )
    {
        return 0;
    }

    return m_lightness[n];
}

uint8_t rtimvBase::lightness( int x, int y )
{
    size_t n = m_qim->pixelIndex( x, y );

    return lightness( n );
}

void rtimvBase::mtxUL_changeImdata( bool newdata )
{
    RTIMV_DEBUG_BREADCRUMB

    std::unique_lock changeLock{ m_changingImData, std::defer_lock };

    bool amChanging = !changeLock.try_lock();

    if( amChanging ) // this means we're already in this function
    {
        return;
    }

    bool resized = false;
    bool resetZoom = false;
    uint32_t planeCount = 0;
    uint32_t plane = 0;
    std::array<std::optional<std::string>, rtimv::imageState::sourceCount> directoryPaths;

    newdata = newdata || m_globalStatsRefresh;

    if( newdata )
    { // mutex scope

        // Get a unique lock on the cal data to allow us to delete it and overwrite it
        std::unique_lock<std::shared_mutex> lock( m_calMutex );

        // Also lock the raw data for the size checks to make sure it doesn't change out from under us
        std::unique_lock<std::mutex> rawlock( m_rawMutex );

        // Check again in case it changed while we were waiting on the lock
        if( !imageValid( 0 ) )
        {
            return;
        }

        // Here we realize we need to resize
        resized = m_images[0]->nx() != m_nx || m_images[0]->ny() != m_ny || !m_qim;
        if( resized || m_images[0]->nz() != m_nz )
        {
            RTIMV_DEBUG_BREADCRUMB

            mtxL_setImsize( m_images[0]->nx(), m_images[0]->ny(), m_images[0]->nz(), lock );

            RTIMV_DEBUG_BREADCRUMB
        }

        RTIMV_DEBUG_BREADCRUMB

        // Get the pixel calculating function
        float ( *_pixel )( rtimvBase *, size_t ) = rawPixel();

        if( _pixel == nullptr )
        {
            return;
        }

        RTIMV_DEBUG_BREADCRUMB

        if( m_nx != m_images[0]->nx() || m_ny != m_images[0]->ny() )
        {
            return;
        }

        planeCount = m_images[0]->nz();
        plane = m_images[0]->imageNo();
        for( size_t i = 0; i < directoryPaths.size() && i < m_images.size(); ++i )
        {
            if( auto *directory = dynamic_cast<fitsDirectory *>( m_images[i] ) )
            {
                directoryPaths[i].emplace( directory->fitsPath() );
            }
        }

        RTIMV_DEBUG_BREADCRUMB

        mtxL_snapshotDisplayMask( _pixel );

        m_saturated = 0;
        for( uint64_t n = 0; n < m_nx * m_ny; ++n )
        {
            // Check for saturation
            if( pixel_noCal( this, n ) >= m_satLevel )
            {
                m_satData[n] = 1;
                ++m_saturated;
            }
            else
            {
                m_satData[n] = 0;
            }

            // Fill in calibrated value
            m_calDataRaw[n] = _pixel( this, n );
        }

        RTIMV_DEBUG_BREADCRUMB

        // Now check the sat image itself
        if( imageValid( 3 ) )
        {
            if( m_nx == m_images[3]->nx() && m_ny == m_images[3]->ny() )
            {
                for( uint64_t n = 0; n < m_nx * m_ny; ++n )
                {
                    if( m_images[3]->pixel( n ) > 0 && m_satData[n] == 0 )
                    {
                        m_satData[n] = 1;
                        ++m_saturated;
                    }
                    // don't set 0 b/c it would override m_satLevel
                }
            }
        }

        if( globalStats().m_enabled )
        {
            mtxL_snapshotGlobalStats();
            m_globalStatsRefresh = false;
        }

    } // unique lock scope -- lock and rawlock release

    { // shared lock scope

        sharedLockT lock( m_calMutex );
        RTIMV_DEBUG_BREADCRUMB

        // If we're here with the lock and qim hasn't been set bail now
        if( !m_qim )
        {
            return;
        }

        // At this point the raw data has been copied into m_calDataRaw.
        // We have released the raw data mutex (rawlock).
        // We shared_lock the caldata mutex to make sure a subsequent call
        // from a different thread doesn't delete the raw allocation.

        RTIMV_DEBUG_BREADCRUMB

        // Filter if desired

        if( m_applyHPFilter || m_applyLPFilter || m_applyMTF )
        {
            mtxL_applyFilter();
            // m_calData is assigned in applyFilter
        }
        else
        {
            m_calData = m_calDataRaw;
        }

        RTIMV_DEBUG_BREADCRUMB

        m_minImageData = std::numeric_limits<float>::max();
        m_maxImageData = -std::numeric_limits<float>::max();

        float imval;

        // get mask function that is just 1 if not valid, otherwise goes into m_mask

        for( uint32_t j = 0; j < m_ny; ++j )
        {
            for( uint32_t i = 0; i < m_nx; ++i )
            {
                imval = calPixel( i, j );

                if( !std::isfinite( imval ) )
                {
                    continue;
                }

                if( imval > m_maxImageData )
                {
                    m_maxImageData = imval;
                }

                if( imval < m_minImageData )
                {
                    m_minImageData = imval;
                }
            }
        }

        RTIMV_DEBUG_BREADCRUMB

        if( !std::isfinite( m_maxImageData ) || !std::isfinite( m_minImageData ) )
        {
            // It should be impossible for them to be infinite by themselves unless it's all NaNs.
            m_maxImageData = 0;
            m_minImageData = 0;
        }

        if( !m_autoScale && ( m_startupScaleLimits.m_min || m_startupScaleLimits.m_max ) )
        {
            float min = m_startupScaleLimits.m_min.value_or( m_minImageData );
            float max = m_startupScaleLimits.m_max.value_or( m_maxImageData );

            // Keep a one-sided limit usable even when the entire image is outside it.
            if( min >= max )
            {
                if( m_startupScaleLimits.m_min )
                {
                    max = std::nextafter( min, std::numeric_limits<float>::max() );
                }
                else
                {
                    min = std::nextafter( max, std::numeric_limits<float>::lowest() );
                }
            }
            if( !std::isfinite( max - min ) )
            {
                if( m_startupScaleLimits.m_min )
                {
                    max = std::midpoint( min, max );
                }
                else
                {
                    min = std::midpoint( min, max );
                }
            }

            minScaleData( min );
            maxScaleData( max );
            m_colormode = rtimv::colormode::user;
        }
        else if( ( resized || m_autoScale ) && m_colormode != rtimv::colormode::minmaxbox )
        {
            minScaleData( m_minImageData );
            maxScaleData( m_maxImageData );
        }
        else if( m_autoScale && m_colormode == rtimv::colormode::minmaxbox )
        {
            mtxL_updateColorBoxScale();
        }

        m_startupScaleLimits = {};

        if( m_statsBox )
        {
            mtxL_calcStatsBox( lock );
        }

        if( globalStats().m_enabled )
        {
            mtxL_calcGlobalStats();
        }

        RTIMV_DEBUG_BREADCRUMB

        mtxL_recolorImpl();

        if( newdata )
        { // mutex scope
            std::lock_guard<std::mutex> lock( m_imageStateMutex );
            m_imageState.m_cube.m_planeCount = planeCount;
            m_imageState.m_cube.m_plane = plane;
            for( size_t i = 0; i < directoryPaths.size(); ++i )
            {
                if( directoryPaths[i] )
                {
                    m_imageState.m_sources[i].m_fitsPath = std::move( *directoryPaths[i] );
                }
            }
        }

        RTIMV_DEBUG_BREADCRUMB

        mtxL_postRecolor( lock );

        RTIMV_DEBUG_BREADCRUMB

        mtxL_postChangeImdata( lock );

        RTIMV_DEBUG_BREADCRUMB

        if( resized )
        {
            // Always switch to zoom 1 after a resize occurs
            resetZoom = true;
        }

        RTIMV_DEBUG_BREADCRUMB

    } // shared mutex scope. - at this point we're done with calData

    RTIMV_DEBUG_BREADCRUMB

    if( resetZoom )
    {
        zoomLevel( 1 );
    }

    const bool notifyGlobalStats = globalStats().m_enabled;
    changeLock.unlock();
    if( notifyGlobalStats )
    {
        m_foundation->emit_globalStatsUpdated();
    }
} // void rtimvBase::mtxUL_changeImdata()

void rtimvBase::mtxL_applyFilter()
{
    const bool doHP = m_applyHPFilter && ( m_hpFilter != rtimv::hpFilter::none ) && ( m_hpfFW > 0 );
    const bool doLP = m_applyLPFilter && ( m_lpFilter != rtimv::lpFilter::none ) && ( m_lpfFW > 0 );

    if( !( doHP || doLP || m_applyMTF ) )
    {
        m_calData = m_calDataRaw;
        return;
    }

    mx::improc::eigenMap<float> imin( m_calDataRaw, m_nx, m_ny );

    if( doHP )
    {
        rtimv::applyHPFilter( m_hpFiltered, imin, m_hpFilter, m_hpfFW, m_filterWork );
        if( doLP )
        {
            rtimv::applyLPFilter( m_lpFiltered, m_hpFiltered, m_lpFilter, m_lpfFW );
            m_calData = m_lpFiltered.data();
        }
        else
        {
            m_calData = m_hpFiltered.data();
        }
    }
    else if( doLP )
    {
        rtimv::applyLPFilter( m_lpFiltered, imin, m_lpFilter, m_lpfFW );
        m_calData = m_lpFiltered.data();
    }
    else
    {
        m_calData = m_calDataRaw;
    }

    if( m_applyMTF )
    {
        mx::improc::eigenMap<float> mtfInput( m_calData, m_nx, m_ny );
        rtimv::calculateMTF( m_mtfImage, mtfInput, m_mtfContext );
        m_calData = m_mtfImage.data();
    }
}

void rtimvBase::mtxL_snapshotDisplayMask( pixelF pixel )
{
    m_calibratedDisplayMask.clear();
    if( pixel != &pixel_applyMask && pixel != &pixel_subDarkApplyMask )
    {
        return;
    }

    const size_t count = static_cast<size_t>( m_nx ) * m_ny;
    using bitIndexT = decltype( m_calibratedDisplayMask.size() );
    if( count > static_cast<size_t>( std::numeric_limits<bitIndexT>::max() ) )
    {
        return;
    }

    for( uint32_t y = 0; y < m_ny; ++y )
    {
        const size_t inputRow = static_cast<size_t>( y ) * m_nx;
        const size_t displayRow = static_cast<size_t>( m_ny - 1 - y ) * m_nx;
        for( uint32_t x = 0; x < m_nx; ++x )
        {
            if( m_images[2]->pixel( inputRow + x ) == 0.0f )
            {
                if( m_calibratedDisplayMask.isEmpty() )
                {
                    m_calibratedDisplayMask.fill( false, static_cast<bitIndexT>( count ) );
                }
                m_calibratedDisplayMask.setBit( static_cast<bitIndexT>( displayRow + x ) );
            }
        }
    }
}

QColor rtimvBase::mtxL_calculateAdaptiveMaskColor( rtimv::maskColorMode mode ) const
{
    if( mode == rtimv::maskColorMode::fixed || m_displayMask.isEmpty() )
    {
        return {};
    }

    std::array<uint64_t, 256> histogram{};
    const int width = m_qim->width();
    const int height = m_qim->height();
    using bitIndexT = decltype( m_displayMask.size() );
    const auto bin = [&]( uint8_t color, bitIndexT pixel )
    {
        if( color >= m_minColor && color <= m_maxColor && !m_displayMask.testBit( pixel ) )
        {
            ++histogram[color];
        }
    };

    uint64_t count = 0;
    constexpr size_t exactPixelLimit = 256 * 256;
    constexpr int sampleTileSize = 4;
    constexpr uint64_t minSampleCount = 16;
    if( static_cast<size_t>( width ) * height > exactPixelLimit )
    {
        // Vary the offset between tiles without changing the sampling pattern from one frame to the next.
        uint32_t sampleState = 0;
        const auto *pixels = m_qim->constBits();
        const auto stride = static_cast<size_t>( m_qim->bytesPerLine() );
        for( int y = 0; y < height; y += sampleTileSize )
        {
            for( int x = 0; x < width; x += sampleTileSize )
            {
                sampleState = 1664525u * sampleState + 1013904223u;
                const auto offset = sampleState >> 28;
                const int sx = std::min( x + static_cast<int>( offset % sampleTileSize ), width - 1 );
                const int sy = std::min( y + static_cast<int>( offset / sampleTileSize ), height - 1 );
                bin( pixels[static_cast<size_t>( sy ) * stride + sx], static_cast<bitIndexT>( sy ) * width + sx );
            }
        }
        count = std::accumulate( histogram.begin(), histogram.end(), uint64_t{ 0 } );
        if( count == 0 && m_displayMask.count( false ) == 0 )
        {
            return {};
        }
    }

    // Use all eligible pixels in small frames and when the sample misses a sparse aperture.
    if( count < minSampleCount )
    {
        histogram.fill( 0 );
        for( int y = 0; y < height; ++y )
        {
            const auto *line = m_qim->constScanLine( y );
            const bitIndexT row = static_cast<bitIndexT>( y ) * width;
            for( int x = 0; x < width; ++x )
            {
                bin( line[x], row + x );
            }
        }
        count = std::accumulate( histogram.begin(), histogram.end(), uint64_t{ 0 } );
    }
    if( count == 0 )
    {
        return {};
    }

    int index = m_minColor;
    switch( mode )
    {
    case rtimv::maskColorMode::mean:
    {
        uint64_t sum = 0;
        for( int i = m_minColor; i <= m_maxColor; ++i )
        {
            sum += i * histogram[i];
        }
        index = static_cast<int>( ( sum + count / 2 ) / count );
        break;
    }
    case rtimv::maskColorMode::median:
    {
        const uint64_t rank = ( count + 1 ) / 2;
        uint64_t cumulative = 0;
        for( ; index < m_maxColor; ++index )
        {
            cumulative += histogram[index];
            if( cumulative >= rank )
            {
                break;
            }
        }
        break;
    }
    case rtimv::maskColorMode::mode:
        index = static_cast<int>( std::max_element( histogram.begin(), histogram.end() ) - histogram.begin() );
        break;
    default:
        return {};
    }

    return QColor::fromRgb( m_qim->color( index ) );
}

void rtimvBase::mtxL_recolorImpl()
{
    /* Here is where we color the qImage*/

    RTIMV_DEBUG_BREADCRUMB

    if( !m_qim )
    {
        return;
    }

    // The ordinary mask is in image coordinates. Saturation highlights retain display precedence.
    m_displayMask = m_applyMTF ? QBitArray{} : m_calibratedDisplayMask;

    RTIMV_DEBUG_BREADCRUMB

    // Get the color index calculating function
    int ( *_index )( float, float, float, int, int );
    switch( m_stretch )
    {
    case rtimv::stretch::log:
        _index = calcPixIndex_log;
        break;
    case rtimv::stretch::pow:
        _index = calcPixIndex_pow;
        break;
    case rtimv::stretch::sqrt:
        _index = calcPixIndex_sqrt;
        break;
    case rtimv::stretch::square:
        _index = calcPixIndex_square;
        break;
    default:
        _index = calcPixIndex_linear;
    }

    RTIMV_DEBUG_BREADCRUMB

    if( m_minScaleData == m_maxScaleData )
    {
        float imval;
        for( uint32_t i = 0; i < m_ny; ++i )
        {
            for( uint32_t j = 0; j < m_nx; ++j )
            {
                imval = calPixel( j, i );
                if( !std::isfinite( imval ) )
                {
                    m_qim->setPixel( j, m_ny - i - 1, m_nanColor );
                    continue;
                }

                m_qim->setPixel( j, m_ny - i - 1, 0 );
            }
        }
    }
    else
    {
        float imval;
        for( uint32_t i = 0; i < m_ny; ++i )
        {
            for( uint32_t j = 0; j < m_nx; ++j )
            {
                imval = calPixel( j, i );

                if( !std::isfinite( imval ) )
                {
                    m_qim->setPixel( j, m_ny - i - 1, m_nanColor );
                    continue;
                }

                int idxVal = _index( imval, m_minScaleData, m_maxScaleData, m_minColor, m_maxColor );
                m_qim->setPixel( j, m_ny - i - 1, idxVal );
            }
        }
    }

    RTIMV_DEBUG_BREADCRUMB

    if( m_applySatMask )
    {
        for( uint32_t j = 0; j < m_ny; ++j )
        {
            for( uint32_t i = 0; i < m_nx; ++i )
            {
                if( satPixel( i, j ) == 1 )
                {
                    const uint32_t y = m_ny - j - 1;
                    m_qim->setPixel( i, y, m_satColor );
                    if( !m_displayMask.isEmpty() )
                    {
                        const size_t index = static_cast<size_t>( y ) * m_nx + i;
                        m_displayMask.clearBit( static_cast<decltype( m_displayMask.size() )>( index ) );
                    }
                }
            }
        }
    }

    m_adaptiveMaskColor = mtxL_calculateAdaptiveMaskColor( m_maskColorMode );

    RTIMV_DEBUG_BREADCRUMB
}

void rtimvBase::mtxUL_recolor()
{
    sharedLockT lock( m_calMutex );
    mtxL_recolor( lock );
}

void rtimvBase::mtxL_recolor( const sharedLockT &lock )
{
    assert( lock.owns_lock() );

    // Check if we're currently changing image data, this means a recolor is about to happen
    std::unique_lock changeLock{ m_changingImData, std::defer_lock };

    bool amChanging = !changeLock.try_lock();

    if( amChanging )
    {
        return;
    }
    /*else
    {
        changeLock.unlock();
    }*/

    mtxL_recolorImpl();

    mtxL_postRecolor( lock );
}

float rtimvBase::minImageData()
{
    return m_minImageData;
}

float rtimvBase::maxImageData()
{
    return m_maxImageData;
}

void rtimvBase::zoomLevel( float zl )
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

void rtimvBase::mtxL_updateColorBoxScale()
{
    if( m_calData == nullptr )
    {
        return;
    }

    normalizeColorBox();

    float min = std::numeric_limits<float>::infinity();
    float max = -std::numeric_limits<float>::infinity();
    for( int64_t j = m_colorBox_j0; j <= m_colorBox_j1; ++j )
    {
        for( int64_t i = m_colorBox_i0; i <= m_colorBox_i1; ++i )
        {
            const float value = calPixel( i, j );
            if( std::isfinite( value ) )
            {
                min = std::min( min, value );
                max = std::max( max, value );
            }
        }
    }

    m_colorBox_min = std::isfinite( min ) ? min : 0;
    m_colorBox_max = std::isfinite( max ) ? max : 0;
    minScaleData( m_colorBox_min );
    maxScaleData( m_colorBox_max );
}

void rtimvBase::normalizeColorBox()
{
    if( m_nx < 2 || m_ny < 2 )
    {
        m_colorBox_i0 = 0;
        m_colorBox_i1 = 0;
        m_colorBox_j0 = 0;
        m_colorBox_j1 = 0;
        return;
    }

    if( m_colorBox_i0 < 0 )
    {
        m_colorBox_i0 = 0;
    }
    else if( m_colorBox_i0 >= (int64_t)m_nx - 1 )
    {
        m_colorBox_i0 = (int64_t)m_nx - 2;
    }

    if( m_colorBox_i1 < 0 )
    {
        m_colorBox_i1 = 0;
    }
    else if( m_colorBox_i1 >= (int64_t)m_nx - 1 )
    {
        m_colorBox_i1 = m_nx - 2;
    }

    if( m_colorBox_i0 > m_colorBox_i1 )
    {
        std::swap( m_colorBox_i0, m_colorBox_i1 );
    }

    if( m_colorBox_j0 < 0 )
    {
        m_colorBox_j0 = 0;
    }
    else if( m_colorBox_j0 >= (int64_t)m_ny - 1 )
    {
        m_colorBox_j0 = (int64_t)m_ny - 2;
    }

    if( m_colorBox_j1 <= 0 )
    {
        m_colorBox_j1 = 0;
    }
    else if( m_colorBox_j1 >= (int64_t)m_ny - 1 )
    {
        m_colorBox_j1 = (int64_t)m_ny - 2;
    }

    if( m_colorBox_j0 > m_colorBox_j1 )
    {
        std::swap( m_colorBox_j0, m_colorBox_j1 );
    }
}

void rtimvBase::normalizeStatsBox()
{
    if( m_nx < 2 || m_ny < 2 )
    {
        m_statsBox_i0 = 0;
        m_statsBox_i1 = 0;
        m_statsBox_j0 = 0;
        m_statsBox_j1 = 0;
        return;
    }

    if( m_statsBox_i0 < 0 )
    {
        m_statsBox_i0 = 0;
    }
    else if( m_statsBox_i0 >= (int64_t)m_nx - 1 )
    {
        m_statsBox_i0 = (int64_t)m_nx - 2;
    }

    if( m_statsBox_i1 < 0 )
    {
        m_statsBox_i1 = 0;
    }
    else if( m_statsBox_i1 >= (int64_t)m_nx - 1 )
    {
        m_statsBox_i1 = (int64_t)m_nx - 2;
    }

    if( m_statsBox_i0 > m_statsBox_i1 )
    {
        std::swap( m_statsBox_i0, m_statsBox_i1 );
    }

    if( m_statsBox_j0 < 0 )
    {
        m_statsBox_j0 = 0;
    }
    else if( m_statsBox_j0 >= (int64_t)m_ny - 1 )
    {
        m_statsBox_j0 = (int64_t)m_ny - 2;
    }

    if( m_statsBox_j1 <= 0 )
    {
        m_statsBox_j1 = 0;
    }
    else if( m_statsBox_j1 >= (int64_t)m_ny - 1 )
    {
        m_statsBox_j1 = (int64_t)m_ny - 2;
    }

    if( m_statsBox_j0 > m_statsBox_j1 )
    {
        std::swap( m_statsBox_j0, m_statsBox_j1 );
    }
}

bool rtimvBase::realTimeStopped()
{
    return m_realTimeStopped;
}

void rtimvBase::realTimeStopped( bool rts )
{
    m_realTimeStopped = rts;

    if( m_realTimeStopped )
    {
        m_foundation->m_imageTimer.stop();
    }
    else
    {
        m_foundation->m_imageTimer.start( m_imageTimeout );
    }
}

void rtimvBase::updateFPS()
{
    return;
}

void rtimvBase::updateAge()
{
    return;
}

void rtimvBase::updateNC()
{
    return;
}
