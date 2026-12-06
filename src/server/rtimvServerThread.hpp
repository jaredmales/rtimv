/** \file rtimvServerThread.hpp
 * \brief Declarations for the rtimvServerThread class
 */

#ifndef rtimvServerThread_hpp
#define rtimvServerThread_hpp

#include "rtimvBase.hpp"

#include <grpcpp/grpcpp.h>

#include <QThread>

#include <mx/app/application.hpp>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>

#include "rtimv.grpc.pb.h"

using namespace mx::app;

#define RTIMV_DEBUG_BREADCRUMB

class rtimvJpegEncoder;

/// Maintain the image and queued replies for one server client session.
class rtimvServerThread : public QThread, public rtimvBase
{
    Q_OBJECT

    friend class rtimvJpegEncoder;

  protected:
    std::string m_uri; ///< The URI for this thread as a server client

    std::shared_ptr<std::vector<std::string>> m_argv; /**< The command line argv.  This is set in the constructor, and
                                                      destroyed after configure is called.*/

    /// Default JPEG quality to use when no per-image startup quality is configured.
    int m_defaultQuality{ 50 };

    /// Configured startup JPEG quality for this image stream.
    int m_startupQuality{ 50 };

    /// True when startup JPEG quality was explicitly configured.
    bool m_startupQualitySet{ false };

    std::atomic<int> m_quality{ 50 }; ///< The JPEG quality factor (0-100).  Default is 50.

    std::atomic<double> m_lastRequest{ 0 }; ///< The time of the last request for an image

    std::atomic<bool> m_asleep{ false };

    std::atomic<int> m_configured{ 0 }; ///< 0 is unconfigured, 1 is configured, -1 is configuration error

    std::atomic<uint32_t> m_activeRpc{ 0 }; ///< Active RPCs and encodes that keep the session registered.

    std::string m_calledName{ "rtimvServer" }; ///< Program called-name used in standardized log prefixes.

    bool m_includeAppName{ true }; ///< True to include called-name in log prefixes.

    /// Monotonic serial assigned to each newly renderable response state.
    std::atomic<uint64_t> m_responseSerial{ 0 };

    /// Serial of the last delivered JPEG, tracked on the image owner thread.
    uint64_t m_lastDeliveredSerial{ 0 };

    /// Orders metadata snapshots and scale writes on the image owner thread.
    uint64_t m_stateRevision{ 0 };

    /// True while a queued pending-image service pass is already scheduled.
    std::atomic<bool> m_servicePendingScheduled{ false };

    /// Custom unary reactor used for queued ImagePlease replies.
    class pendingImageReactor;

    /// One queued ImagePlease request waiting for the next deliverable response.
    struct pendingImageRequest
    {
        pendingImageReactor *m_reactor{ nullptr }; ///< Custom reactor finished when this pending request is served.

        remote_rtimv::Image *m_reply{ nullptr }; ///< Reply payload populated when the request is fulfilled.

        /// Whether this client can use the optional display-mask payload.
        bool m_includeDisplayMask{ false };

        /// Statistic requested for the display-mask fill in this reply.
        rtimv::maskColorMode m_maskColorMode{ rtimv::maskColorMode::fixed };

        double m_enqueueTime{ 0 }; ///< Monotonic enqueue time in seconds for timeout accounting.

        std::atomic<bool> m_cancelled{ false }; ///< True once gRPC reports client-side cancellation for this request.

        std::atomic<bool> m_done{ false }; ///< True once gRPC has fully completed this request.

        std::atomic<bool> m_finished{ false }; ///< True once Finish has been issued for this request.

        /// Attempt to finish this request exactly once.
        bool finish( const grpc::Status &status /**< [in] final RPC status */ );
    };

    /// Mutex guarding the pending ImagePlease queue.
    std::mutex m_pendingImageMutex;

    /// FIFO image credits. The request being encoded remains eligible for cancellation and timeouts.
    std::deque<std::shared_ptr<pendingImageRequest>> m_pendingImageRequests;

    /// Shared encoder, owned by the server and called on the image owner thread.
    rtimvJpegEncoder &m_jpegEncoder;

    /// True when the encoder has queued this session for capacity.
    bool m_waitingForEncoder{ false };

    /// Request reserved by the running encode, even if its RPC has already expired.
    std::shared_ptr<pendingImageRequest> m_encodingRequest;

    /// Metadata captured with the pixels, kept separate from the live gRPC reply during encoding.
    remote_rtimv::Image m_encodingReply;

    /// Mark the current rendered response dirty and advance the response serial.
    void markResponseDirty();

    /// Populate reply metadata from the current server-thread state.
    void populateImageReply( remote_rtimv::Image *reply /**< [in] reply payload to populate */ );

    /// Copy display-mask data from the same frame as the JPEG snapshot.
    void mtxL_copyDisplayMask( remote_rtimv::Image &reply, /**< [out] Reply receiving the mask payload. */
                               bool includeDisplayMask,    /**< [in] Whether to include mask bits. */
                               rtimv::maskColorMode mode,  /**< [in] Requested adaptive fill statistic. */
                               const uniqueLockT &lock     /**< [in] Held exclusive calibration lock. */
    );

    /// Schedule queued servicing of pending image requests on the Qt side.
    void schedulePendingImageService();

    /// Serve one request or wait for encoder capacity on the image owner thread.
    void serviceImageRequest( bool encoderAvailable /**< [in] The encoder granted this session a slot. */ );

    /// Deliver an encoded reply if its request is still live and release the session's encode slot.
    void finishImageEncode( std::string jpeg, /**< [in] Encoded bytes or an empty result on failure. */
                            bool stopping     /**< [in] The encoder is shutting down. */
    );

  public:
    /// Construct a client image session and save its startup settings.
    rtimvServerThread( const std::string &uri,                         /**< [in] client uri */
                       std::shared_ptr<std::vector<std::string>> argv, /**< [in] The argv vector. */
                       int defaultQuality,            /**< [in] default JPEG quality when not configured per image */
                       const std::string &calledName, /**< [in] Program called-name for log prefixes. */
                       bool includeAppName,           /**< [in] True to include called-name in log prefixes. */
                       rtimvJpegEncoder &jpegEncoder, /**< [in] Shared JPEG encoder for this server. */
                       QObject *parent = nullptr      /**< [in] [opt] the parent of this thread */
    );

    /// Destroy a retired image session after its worker thread has finished.
    ~rtimvServerThread();

    /// Register server-thread-specific config options, including per-image JPEG quality.
    virtual void setupConfig();

    /// Load server-thread-specific config values after the base image configuration is parsed.
    virtual void loadConfig();

    /// Apply startup settings and start the image polling timer.
    void configure();

    /// Return the current configuration result.
    int configured();

  signals:
    /// Notify observers that an image has been rendered.
    void rendered();

  public:
    /// Record that the image source has produced its first frame.
    virtual void onConnect();

    /// Check the caller's exclusive lock after the frame dimensions change.
    virtual void mtxL_postSetImsize( const uniqueLockT &lock /**< [in] Held calibration lock. */ );

    /// Ignore viewer zoom changes in the headless image session.
    virtual void post_zoomLevel();

  public:
    /// Recolor the current image while holding the calibration lock.
    void mtxUL_recolor();

    /// Mark the recolored image ready to send after an exclusive update.
    virtual void mtxL_postRecolor( const uniqueLockT &lock /**<[in] a unique mutex lock which is locked*/ );

    /// Mark the recolored image ready to send after a shared-lock update.
    virtual void mtxL_postRecolor( const sharedLockT &lock /**<[in] a shared mutex lock which is locked*/ );

    /// Check the caller's lock after changing calibrated image data.
    virtual void mtxL_postChangeImdata( const sharedLockT &lock /**<[in] a shared mutex lock which is locked*/ );

    /// Handle a color-mode update in the headless session.
    virtual void mtxL_postColormode( rtimv::colormode m,     /**< [in] Selected color mode. */
                                     const sharedLockT &lock /**< [in] Held calibration lock. */
    );

    /// Read a calibrated pixel on the image owner thread after checking the buffer and bounds.
    bool readPixel( uint32_t x,  /**< [in] Column in the image. */
                    uint32_t y,  /**< [in] Row in the image. */
                    float &value /**< [out] Calibrated value when the pixel is available. */
    );

    /// Apply a scale limit and return the session revision acknowledging it.
    uint64_t setScaleLimit( bool maximum, /**< [in] True to set the upper limit, false for the lower limit. */
                            float limit   /**< [in] Requested display scale limit. */
    );

    /// Return the current JPEG quality.
    int quality();

    /// Set JPEG quality and schedule a fresh reply if quality changed.
    void quality( int q /**< [in] JPEG quality, clamped to 0 through 100. */ );

    /// Return the time of the most recent image-related request.
    double lastRequest();

    /// Store the time of the most recent image-related request.
    void lastRequest( double lr /**< [in] Request timestamp, or a negative value to use the current time. */ );

    /// Return the elapsed time since the most recent image-related request.
    double sinceLastRequest();

    /// Check whether the image timer is paused for idleness.
    bool asleep();

    /// Acquire a session lifetime reference for an RPC or encode.
    void rpcBegin();

    /// Release a session lifetime reference held by an RPC or encode.
    void rpcEnd();

    /// Get the number of outstanding RPC and encode lifetime references.
    uint32_t rpcActive();

    /// Queue one pending ImagePlease request for the next deliverable response.
    void enqueueImageRequest( std::shared_ptr<pendingImageRequest> request /**< [in] pending request to enqueue */
    );

    /// Create and enqueue a custom unary reactor for one ImagePlease request.
    grpc::ServerUnaryReactor *
    newImagePleaseReactor( remote_rtimv::Image *reply,               /**< [in] reply payload owned by gRPC */
                           const remote_rtimv::ImageRequest &options /**< [in] requested frame options */
    );

    /// Drop cancelled pending requests and expire old ones on the image owner thread.
    void prunePendingImageRequests( double timeoutSeconds /**< [in] timeout applied to queued requests in seconds */ );

    /// Get the number of queued pending ImagePlease requests.
    size_t pendingImageRequests();

  signals:
    /// Schedule a pass over the waiting image requests.
    void servicePending();

    /// Notify the owner thread that the session may be idle.
    void gotosleep();

  public:
    /// Queue an idle notification from the reaper to the image owner thread.
    void emit_gotosleep();

  public slots:
    /// Attempt to serve one pending ImagePlease request with the newest available response.
    void servicePendingImageRequests();

    /// Pause the image timer if the session is still idle.
    void sleep();

    /// Resume the image timer on the image owner thread.
    void wakeup();
};

#endif // rtimvServerThread_hpp
