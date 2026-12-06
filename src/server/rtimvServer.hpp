
/** \file rtimvServer.hpp
 * \brief Declarations for the rtimvServer class
 *
 *
 */

#ifndef rtimvServer_hpp
#define rtimvServer_hpp

#include <grpcpp/ext/proto_server_reflection_plugin.h>
#include <grpcpp/grpcpp.h>
#include <grpcpp/health_check_service_interface.h>

#include <iostream>
#include <memory>
#include <string>
#include <format>
#include <functional>
#include <mutex>
#include <shared_mutex>

#include "rtimv.grpc.pb.h"

using grpc::CallbackServerContext;
using grpc::Server;
using grpc::ServerBuilder;
using grpc::ServerUnaryReactor;
using grpc::Status;

#include <mx/app/application.hpp>

#include "rtimvJpegEncoder.hpp"
#include "rtimvServerThread.hpp"
#include "rtimvColorGRPC.hpp"
#include "rtimvFilterGRPC.hpp"

#define RTIMV_DEBUG_BREADCRUMB

class rtimvServer : public QObject, public mx::app::application, public remote_rtimv::rtimv::CallbackService
{
    Q_OBJECT

  public:
    /// Type of mutex lock used for insertion and deletion
    typedef std::unique_lock<std::shared_mutex> uniqueLockT;

    /// Type of mutex lock used for read and write
    typedef std::shared_lock<std::shared_mutex> sharedLockT;

  protected:
    std::string m_serverAddress{ "0.0.0.0" }; ///< Host/interface address the grpc server listens on.

    int m_port{ 7000 }; ///< Port the grpc server listens on.

    float m_waitTimeout = 1; ///< Time to wait for a new image to be ready before timing out, in s.  Default is 1 s.

    int m_waitSleep = 100; ///< Time to sleep while waiting for a new image, in ms.  Default is 100 ms.

    float m_clientSleep{ 10 }; /**< Time in seconds after which a thread with no requests will be put
                                    to sleep.  Default is 10 s.*/

    float m_clientDisconnect{ 120 }; /**< Time in seconds after which a thread with no requests will be disconnected.
                                          Default is 120 s.*/

    int m_qualityDefault{ 50 }; ///< Default JPEG quality for new image threads when no per-image value is configured.

    int m_jpegThreads{ 0 }; ///< JPEG worker limit, with zero selecting the automatic default at startup.

    /// Shared rtimvBase-compatible startup defaults loaded from the server config.
    rtimvBase::startupConfig m_baseConfigDefaults;

    bool m_logAppName{ true }; ///< True to include called-name in log prefixes.

    std::string m_calledName{ "rtimvServer" }; ///< Program called-name used in standardized log prefixes.

    /// Mutex for locking access to the client list
    /** Most uses require non-exclusive shared-locking for readings.
     *  Is exclusively locked for insertion and deletion.
     */
    std::shared_mutex m_clientMutex;

  public:
    /// Container for client configuration information during connections
    struct configSpec
    {
        std::string m_uri; ///< The URI of the client

        remote_rtimv::Config m_config; ///< Settings copied from the client request for queued setup.

        /// Store settings for a client session that has requested configuration.
        configSpec( const std::string &uri,            /**< [in] Client endpoint. */
                    const remote_rtimv::Config *config /**< [in] Client configuration to copy, if provided. */
        );
    };

    /// Load server settings and start listening for gRPC requests.
    rtimvServer( int argc,                 /**< [in] Number of command-line arguments. */
                 char **argv,              /**< [in] Command-line arguments. */
                 QObject *Parent = nullptr /**< [in] Optional Qt parent object. */
    );

    /// Destroy the server object.
    ~rtimvServer();

    /// Register server and image startup configuration options.
    virtual void setupConfig();

    /// Read server and image startup configuration.
    virtual void loadConfig();

    /// Start the gRPC service and monitor idle client sessions.
    void startServer();

  protected:
    QThread *m_serverThread{ nullptr }; ///< Runs the listener and session retirement loop.

    typedef std::unordered_map<std::string, rtimvServerThread *>::value_type clientT;
    /// Client sessions registered for request dispatch and idle retirement.
    std::unordered_map<std::string, rtimvServerThread *> m_clients;

    /// Shared JPEG pool, drained before the session registry is destroyed.
    rtimvJpegEncoder m_jpegEncoder;

    /// Queue an RPC operation on the session's Qt thread and keep the session active until gRPC completes it.
    ServerUnaryReactor *dispatchImageRpc(
        CallbackServerContext *context,                        /**< [in] gRPC context for the request. */
        std::function<Status( rtimvServerThread * )> operation /**< [in] Operation to run on the session. */
    );

    /// Configure image sources and startup settings for a client session.
    ServerUnaryReactor *Configure( CallbackServerContext *context,      /**< [in] gRPC request context. */
                                   const remote_rtimv::Config *request, /**< [in] Image source and startup settings. */
                                   remote_rtimv::ConfigResult *reply /**< [out] Configuration outcome and client ID. */
                                   ) override;

    /// Set the image color table.
    ServerUnaryReactor *
    SetColorbar( CallbackServerContext *context,               /**< [in] gRPC request context. */
                 const remote_rtimv::ColorbarRequest *request, /**< [in] Color table and redraw option. */
                 remote_rtimv::ColorbarResponse *reply         /**< [out] Empty response. */
                 ) override;

    /// Set how the display scale is selected.
    ServerUnaryReactor *SetColormode( CallbackServerContext *context,                /**< [in] gRPC request context. */
                                      const remote_rtimv::ColormodeRequest *request, /**< [in] Requested color mode. */
                                      remote_rtimv::ColormodeResponse *reply         /**< [out] Empty response. */
                                      ) override;

    /// Set the display stretch function.
    ServerUnaryReactor *
    SetColorstretch( CallbackServerContext *context,                   /**< [in] gRPC request context. */
                     const remote_rtimv::ColorstretchRequest *request, /**< [in] Requested stretch function. */
                     remote_rtimv::ColorstretchResponse *reply         /**< [out] Empty response. */
                     ) override;

    /// Set the lower display scale limit.
    ServerUnaryReactor *
    SetMinScale( CallbackServerContext *context,            /**< [in] gRPC request context. */
                 const remote_rtimv::ScaleRequest *request, /**< [in] New lower limit. */
                 remote_rtimv::ScaleResponse *reply         /**< [out] Revision acknowledging the lower limit. */
                 ) override;

    /// Set the upper display scale limit.
    ServerUnaryReactor *
    SetMaxScale( CallbackServerContext *context,            /**< [in] gRPC request context. */
                 const remote_rtimv::ScaleRequest *request, /**< [in] New upper limit. */
                 remote_rtimv::ScaleResponse *reply         /**< [out] Revision acknowledging the upper limit. */
                 ) override;

    /// Set the interval used to poll for new frames.
    ServerUnaryReactor *
    SetImageTimeout( CallbackServerContext *context,                   /**< [in] gRPC request context. */
                     const remote_rtimv::ImageTimeoutRequest *request, /**< [in] Polling interval in milliseconds. */
                     remote_rtimv::ImageTimeoutResponse *reply         /**< [out] Empty response. */
                     ) override;

    /// Set JPEG quality for remote image replies.
    ServerUnaryReactor *SetQuality( CallbackServerContext *context,              /**< [in] gRPC request context. */
                                    const remote_rtimv::QualityRequest *request, /**< [in] JPEG quality. */
                                    remote_rtimv::QualityResponse *reply         /**< [out] Empty response. */
                                    ) override;

    /// Recalculate the limits for the current display mode.
    ServerUnaryReactor *Restretch( CallbackServerContext *context,                /**< [in] gRPC request context. */
                                   const remote_rtimv::RestretchRequest *request, /**< [in] Empty request. */
                                   remote_rtimv::RestretchResponse *reply         /**< [out] Empty response. */
                                   ) override;

    /// Enable or disable automatic image scaling.
    ServerUnaryReactor *
    SetAutoscale( CallbackServerContext *context,                /**< [in] gRPC request context. */
                  const remote_rtimv::AutoscaleRequest *request, /**< [in] Requested autoscale state. */
                  remote_rtimv::AutoscaleResponse *reply         /**< [out] Empty response. */
                  ) override;

    /// Enable or disable dark subtraction.
    ServerUnaryReactor *
    SetSubDark( CallbackServerContext *context,              /**< [in] gRPC request context. */
                const remote_rtimv::SubDarkRequest *request, /**< [in] Requested dark-subtraction state. */
                remote_rtimv::SubDarkResponse *reply         /**< [out] Empty response. */
                ) override;

    /// Enable or disable the ordinary image mask.
    ServerUnaryReactor *
    SetApplyMask( CallbackServerContext *context,                /**< [in] gRPC request context. */
                  const remote_rtimv::ApplyMaskRequest *request, /**< [in] Requested image-mask state. */
                  remote_rtimv::ApplyMaskResponse *reply         /**< [out] Empty response. */
                  ) override;

    /// Enable or disable the saturation overlay.
    ServerUnaryReactor *
    SetApplySatMask( CallbackServerContext *context,                   /**< [in] gRPC request context. */
                     const remote_rtimv::ApplySatMaskRequest *request, /**< [in] Requested saturation-overlay state. */
                     remote_rtimv::ApplySatMaskResponse *reply         /**< [out] Empty response. */
                     ) override;

    /// Select the high-pass filter.
    ServerUnaryReactor *
    SetHPFilter( CallbackServerContext *context,               /**< [in] gRPC request context. */
                 const remote_rtimv::HPFilterRequest *request, /**< [in] Requested high-pass filter. */
                 remote_rtimv::HPFilterResponse *reply         /**< [out] Empty response. */
                 ) override;

    /// Set the high-pass filter width.
    ServerUnaryReactor *SetHPFW( CallbackServerContext *context,                  /**< [in] gRPC request context. */
                                 const remote_rtimv::FilterWidthRequest *request, /**< [in] Requested filter width. */
                                 remote_rtimv::FilterWidthResponse *reply         /**< [out] Empty response. */
                                 ) override;

    /// Enable or disable high-pass filtering.
    ServerUnaryReactor *
    SetApplyHPFilter( CallbackServerContext *context,                  /**< [in] gRPC request context. */
                      const remote_rtimv::ApplyFilterRequest *request, /**< [in] Requested filter state. */
                      remote_rtimv::ApplyFilterResponse *reply         /**< [out] Empty response. */
                      ) override;

    /// Select the low-pass filter.
    ServerUnaryReactor *
    SetLPFilter( CallbackServerContext *context,               /**< [in] gRPC request context. */
                 const remote_rtimv::LPFilterRequest *request, /**< [in] Requested low-pass filter. */
                 remote_rtimv::LPFilterResponse *reply         /**< [out] Empty response. */
                 ) override;

    /// Set the low-pass filter width.
    ServerUnaryReactor *SetLPFW( CallbackServerContext *context,                  /**< [in] gRPC request context. */
                                 const remote_rtimv::FilterWidthRequest *request, /**< [in] Requested filter width. */
                                 remote_rtimv::FilterWidthResponse *reply         /**< [out] Empty response. */
                                 ) override;

    /// Enable or disable low-pass filtering.
    ServerUnaryReactor *
    SetApplyLPFilter( CallbackServerContext *context,                  /**< [in] gRPC request context. */
                      const remote_rtimv::ApplyFilterRequest *request, /**< [in] Requested filter state. */
                      remote_rtimv::ApplyFilterResponse *reply         /**< [out] Empty response. */
                      ) override;

    /// Check session reachability without waking the image owner.
    ServerUnaryReactor *Ping( CallbackServerContext *context,           /**< [in] gRPC request context. */
                              const remote_rtimv::PingRequest *request, /**< [in] Empty request. */
                              remote_rtimv::PingResponse *reply         /**< [out] Empty response. */
                              ) override;

    /// Queue one request for a fresh image or a status update.
    ServerUnaryReactor *
    ImagePlease( CallbackServerContext *context,            /**< [in] gRPC request context. */
                 const remote_rtimv::ImageRequest *request, /**< [in] Options for the next image reply. */
                 remote_rtimv::Image *reply                 /**< [out] Image pixels, metadata, or status. */
                 ) override;

    /// Set global-statistics enablement and mask selection together.
    ServerUnaryReactor *
    SetGlobalStats( CallbackServerContext *context,                  /**< [in] gRPC request context. */
                    const remote_rtimv::GlobalStatsRequest *request, /**< [in] Requested statistics settings. */
                    remote_rtimv::GlobalStatsResponse *reply         /**< [out] Empty response. */
                    ) override;

    /// Enable or disable modulation transfer function display.
    ServerUnaryReactor *
    SetApplyMTF( CallbackServerContext *context,               /**< [in] gRPC request context. */
                 const remote_rtimv::ApplyMTFRequest *request, /**< [in] Requested MTF display state. */
                 remote_rtimv::ApplyMTFResponse *reply         /**< [out] Empty response. */
                 ) override;

    /// Set the cube playback direction.
    ServerUnaryReactor *CubeDir( CallbackServerContext *context,              /**< [in] gRPC request context. */
                                 const remote_rtimv::CubeDirRequest *request, /**< [in] Requested playback direction. */
                                 remote_rtimv::CubeDirResponse *reply         /**< [out] Empty response. */
                                 ) override;

    /// Select a cube frame.
    ServerUnaryReactor *CubeFrame( CallbackServerContext *context,                /**< [in] gRPC request context. */
                                   const remote_rtimv::CubeFrameRequest *request, /**< [in] Requested frame index. */
                                   remote_rtimv::CubeFrameResponse *reply         /**< [out] Empty response. */
                                   ) override;

    /// Advance cube playback by one frame.
    ServerUnaryReactor *UpdateCube( CallbackServerContext *context,                 /**< [in] gRPC request context. */
                                    const remote_rtimv::UpdateCubeRequest *request, /**< [in] Empty request. */
                                    remote_rtimv::UpdateCubeResponse *reply         /**< [out] Empty response. */
                                    ) override;

    /// Advance the cube relative to its current frame.
    ServerUnaryReactor *
    CubeFrameDelta( CallbackServerContext *context,                     /**< [in] gRPC request context. */
                    const remote_rtimv::CubeFrameDeltaRequest *request, /**< [in] Signed frame offset. */
                    remote_rtimv::CubeFrameDeltaResponse *reply         /**< [out] Empty response. */
                    ) override;

    /// Read a calibrated pixel from the currently processed image.
    ServerUnaryReactor *GetPixel( CallbackServerContext *context,     /**< [in] gRPC request context. */
                                  const remote_rtimv::Coord *request, /**< [in] Pixel coordinates. */
                                  remote_rtimv::Pixel *reply          /**< [out] Pixel value and validity. */
                                  ) override;

    /// Read the key of a configured source image.
    ServerUnaryReactor *GetImageName( CallbackServerContext *context,                /**< [in] gRPC request context. */
                                      const remote_rtimv::ImageNameRequest *request, /**< [in] Source image index. */
                                      remote_rtimv::ImageNameResponse *reply /**< [out] Source key and validity. */
                                      ) override;

    /// Read descriptive information about a source image.
    ServerUnaryReactor *GetInfo( CallbackServerContext *context,           /**< [in] gRPC request context. */
                                 const remote_rtimv::InfoRequest *request, /**< [in] Source image index. */
                                 remote_rtimv::InfoResponse *reply /**< [out] Source description and validity. */
                                 ) override;

    /// Read the current age of each source image.
    ServerUnaryReactor *GetAges( CallbackServerContext *context,           /**< [in] gRPC request context. */
                                 const remote_rtimv::AgesRequest *request, /**< [in] Empty request. */
                                 remote_rtimv::AgesResponse *reply /**< [out] Ages and validity for all source slots. */
                                 ) override;

    /// Read the current plane number of a source image.
    ServerUnaryReactor *
    GetImageNo( CallbackServerContext *context,              /**< [in] gRPC request context. */
                const remote_rtimv::ImageNoRequest *request, /**< [in] Source image index. */
                remote_rtimv::ImageNoResponse *reply         /**< [out] Current plane number and validity. */
                ) override;

    /// Update the color-box region and calculate its scale range.
    ServerUnaryReactor *ColorBox( CallbackServerContext *context,   /**< [in] gRPC request context. */
                                  const remote_rtimv::Box *request, /**< [in] Requested region in image coordinates. */
                                  remote_rtimv::MinvalMaxval *reply /**< [out] Calculated limits and validity. */
                                  ) override;

    /// Redraw the current image with the current display settings.
    ServerUnaryReactor *Recolor( CallbackServerContext *context,              /**< [in] gRPC request context. */
                                 const remote_rtimv::RecolorRequest *request, /**< [in] Empty request. */
                                 remote_rtimv::RecolorResponse *reply         /**< [out] Empty response. */
                                 ) override;

    /// Update or disable the region for box statistics.
    ServerUnaryReactor *StatsBox( CallbackServerContext *context,   /**< [in] gRPC request context. */
                                  const remote_rtimv::Box *request, /**< [in] Requested region in image coordinates. */
                                  remote_rtimv::StatsValues *reply  /**< [out] Calculated statistics and validity. */
                                  ) override;

  signals:

    /// Queue configuration work for the server's Qt thread.
    void gotConfigure( const configSpec *spec /**< [in] Settings transferred to the receiving slot. */ );

  protected slots:

    /// Create and configure a session from the queued client settings.
    void doConfigure( const configSpec *cspec /**< [in] Settings consumed by this slot. */ );
};

#endif // rtimvServer_hpp
