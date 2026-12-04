/** \file fitsDirectory.hpp
 * \brief Declarations for the rtimvImage FITS management class fitsDirectory
 */

#ifndef rtimv_fitsDirectory_hpp
#define rtimv_fitsDirectory_hpp

#include <fitsio.h>
#include <filesystem>
#include <memory>
#include <string_view>

#include "../rtimvImage.hpp"

#include "pixaccess.hpp"

/// Directory of FITS files interface
/** Each FITS file in the directory is a plane. The selected plane index is retained when the directory or
 * its displayed file changes, and clamped to the last plane if the directory shrinks.
 */
struct fitsDirectory : public rtimvImage
{

    Q_OBJECT

  protected:
    std::string m_dirPath; ///< The path to the directory containing fits images.

    /// FITS files in playback order, resolved from the configured directory.
    std::vector<std::string> m_fileList;

    bool m_reported{ false }; ///< Switch to provide reporting errors only once.

    /// Directory modification time captured before the last successful scan.
    std::filesystem::file_time_type m_lastDirectoryWriteTime;

    /// File modification time captured before the displayed plane was read.
    std::filesystem::file_time_type m_lastPlaneWriteTime;

    int m_imageTimeout{ 1000 }; ///< The timeout for checking for shared memory file existence.

    int m_timeout{ 100 }; ///< The image display timeout, should be set from the managing process.  Only used for F.P.S.
                          ///< calculations.

    uint32_t m_nx{ 0 }; ///< Size of the image in pixels in the x direction (horizontal on screen)

    uint32_t m_ny{ 0 }; ///< Size of the image in pixels in the y direction (vertical on screen)

    uint32_t m_imageNo{ 0 }; ///< The current image number.

    uint32_t m_nextImageNo{ 0 }; ///< The next image number.

    size_t m_typeSize{ sizeof( float ) }; ///< Native source bytes per pixel as stored in the FITS file.

    std::unique_ptr<float[]> m_data; ///< Owns the pixels for the displayed FITS frame.

    QTimer m_timer; ///< When this times out we check for a new image.

    bool m_imageFound{ false }; ///< The directory is attached and a plane is available.

    bool m_imageUpdated{ false }; ///< Flag denoting whether the image update has been reported on a call to update().

    int m_fps_counter{ 0 };
    int m_age_counter{ 0 };

  public:
    /// Require callers to supply the image-access mutex.
    fitsDirectory() = delete;

    /// Only c'tor
    fitsDirectory( std::mutex *mut /**< [in] Mutex protecting image access. */ );

    /// Set the image key to the directory path
    /**
     * \returns 0 on success
     * \returns -1 on error
     */
    int imageKey( const std::string &sn /**< [in] the new directory path*/ );

    /// Get the configured directory key.
    std::string imageKey();

    /// Get the file path for the loaded directory plane, or an empty view before a plane is loaded.
    std::string_view fitsPath() const;

    /// Get the image name derived from the key.
    /**
     * The name will be the file name stripped of the path and extension
     *
     * \returns the image name
     */
    std::string imageName();

    /// Set the image-checking timeout
    void imageTimeout( int st /**< [in] the new timeout in milliseconds */ );

    /// Get the shared-memory timeout
    int imageTimeout();

    /// Set the managing processes display timeout, which is only used for F.P.S. calculations
    void timeout( int to /**< [in] the new timeout in milliseconds */ );

    /// Get the image dimension in the x direction.
    /** Units are pixels.
     *
     * \returns the current value of m_nx;
     */
    uint32_t nx();

    /// Get the image dimension in the y direction.
    /** Units are pixels.
     *
     * \returns the current value of m_ny;
     */
    uint32_t ny();

    /// Get the number of images.
    /** Must be at least 1. If greater than 1 this is a cube.
     *
     * \returns the current z dimension;
     */
    uint32_t nz();

    /// Get the default cube playback mode for a FITS Directory
    /**
     *  Specifies that should playback should be on when a
     *  FITS directory is opened
     */
    virtual bool defaultCubeMode();

    /// Get the current image in the cube.
    /**
     * \returns the current image number;
     */
    uint32_t imageNo();

    /// Set the current image in the cube.
    /**
     */
    virtual void imageNo( uint32_t ino /**< [in] the new image number to display */ );

    /// Increment the current image number.
    /** Cause the next image in the cube to be presented as an update on the
     *  next call to update().
     *
     */
    virtual void incImageNo();

    /// Decrement the current image number.
    /** Cause the previous image in the cube to be presented as an update on the
     *  next call to update().
     *
     */
    virtual void decImageNo();

    /// Change the current image number by an offset.
    /** Causes a new image in the cube to be presented as an update on the
     *  next call to update().
     *
     */
    virtual void deltaImageNo( int32_t dino /**< [in] the change in image number */ );

    /// Get the image acquisition time
    /** Gets the acquisition time converted to double, giving time since the epoch.
     *
     * \returns the time the current image was acquired.
     */
    double imageTime();

  public slots:
    /// Retry loading the directory and its selected plane.
    void imageTimerout();

  signals:
    /// Notify listeners after the directory connects and loads a plane.
    void connected();

  public:
    /// Open the FITS file and read the image.
    /**
     * \returns 0 on success
     * \returns -1 on error
     */
    int readImage( size_t imno /**< [in] Index into the ordered FITS file list. */ );

    /// Load the directory and its selected plane, then enter the connected state.
    void imConnect();

    /// Refresh a changed directory or displayed file, or load the requested plane.
    int update();

    /// Cleanup image memory and enter the disconnected state.
    void detach();

    /// Returns `true` if this instance is attached to its stream and has valid data.  `false` otherwise.
    bool valid();

  protected:
    /*** Real time frames per second ***/

    double m_lastImageTime{ 0 };

    double m_fpsTime{ 0 }; ///< The current image time.

    double m_fpsTime0{ 0 }; ///< The reference time for calculate f.p.s.

    uint64_t m_fpsFrame0{ 0 }; ///< The reference frame number for calculaiting f.p.s.

    float m_fpsEst{ 0 }; ///< The current f.p.s. estimate.

  public:
    /// Get the estimated frame rate.
    float fpsEst();

    /// Update the f.p.s. estimate for this source.
    void update_fps();

    float ( *pixget )( void *, size_t ){ nullptr }; ///< Pointer to a function to extract the image data as a float.

  public:
    /// Read a pixel from the displayed plane.
    float pixel( size_t n /**< [in] Linear index in the current frame. */ );

    /// Get the native source bytes per pixel.
    size_t bytesPerPixel();

    /// Report the dimensions and path of the displayed FITS frame.
    std::vector<std::string> info();

  private:
    /// Scan the directory and load the plane at the current index, clamping if necessary.
    bool reloadDirectory( std::filesystem::file_time_type writeTime /**< [in] Directory modification time. */ );

    /// Read the plane and record its file modification time on success.
    int readImageFile( const std::string &path /**< [in] Path to the FITS file. */ );
};

#endif // rtimv_fitsDirectory_hpp
