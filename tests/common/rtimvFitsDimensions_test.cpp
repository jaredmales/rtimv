/** \file rtimvFitsDimensions_test.cpp
 * \brief Exercise FITS dimensions, plane selection, and live reloads through both image sources.
 */

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>

#include "images/fitsDirectory.hpp"
#include "images/fitsImage.hpp"

namespace
{

/// Fail the test with a diagnostic even in a release build.
void require( bool condition,        /**< [in] Required test condition. */
              const char *diagnostic /**< [in] Description to report on failure. */
)
{
    if( !condition )
    {
        throw std::runtime_error( diagnostic );
    }
}

/// Write a small FITS image whose pixel values increase in storage order.
void writeImage( const QString &path,    /**< [in] Path for the new fixture. */
                 std::vector<long> axes, /**< [in] FITS axes in storage order. */
                 float firstPixel = 1.0f /**< [in] Value of the first pixel. */
)
{
    const auto count = std::accumulate( axes.begin(), axes.end(), 1L, std::multiplies<long>{} );
    std::vector<float> pixels( static_cast<size_t>( count ) );
    std::iota( pixels.begin(), pixels.end(), firstPixel );

    fitsfile *file = nullptr;
    int status = 0;
    fits_create_file( &file, path.toStdString().c_str(), &status );
    require( status == 0, "could not create a FITS fixture" );
    fits_create_img( file, FLOAT_IMG, static_cast<int>( axes.size() ), axes.data(), &status );
    fits_write_img( file, TFLOAT, 1, count, pixels.data(), &status );
    int closeStatus = 0;
    fits_close_file( file, &closeStatus );
    require( status == 0 && closeStatus == 0, "could not write a FITS fixture" );
}

/// Modify the last pixel of a 3-by-2 fixture without replacing its directory entry.
void rewritePixel( const std::string &path, /**< [in] Path to the existing fixture. */
                   float value              /**< [in] New value for the last pixel. */
)
{
    const auto writeTime = std::filesystem::last_write_time( path );
    fitsfile *file = nullptr;
    int status = 0;
    fits_open_file( &file, path.c_str(), READWRITE, &status );
    require( status == 0, "could not open a FITS fixture for modification" );
    fits_write_img( file, TFLOAT, 6, 1, &value, &status );
    int closeStatus = 0;
    fits_close_file( file, &closeStatus );
    require( status == 0 && closeStatus == 0, "could not modify the FITS fixture in place" );
    std::filesystem::last_write_time( path, writeTime + std::chrono::seconds( 2 ) );
}

/// Verify that a directory cube retains its plane index through live reloads.
void testDirectoryReloads( QDir &root,        /**< [in] Root of the temporary fixtures. */
                           std::mutex &access /**< [in] Mutex protecting image access. */
)
{
    require( root.mkdir( "live" ), "could not create the live FITS directory" );
    const auto key = root.filePath( "live/" ).toStdString();
    const auto active = root.filePath( "live/b.fits" ).toStdString();
    const auto last = root.filePath( "live/c.fits" ).toStdString();
    writeImage( root.filePath( "live/a.fits" ), { 3, 2 }, 10 );
    writeImage( root.filePath( "live/b.fits" ), { 3, 2 }, 20 );
    writeImage( root.filePath( "live/c.fits" ), { 3, 2 }, 30 );
    const auto directoryWriteTime = std::filesystem::last_write_time( key );

    fitsDirectory directory( &access );
    directory.imageKey( key );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.nz() == 3,
             "live FITS directory did not load its first plane" );
    directory.imageNo( 1 );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 1 && directory.pixel( 5 ) == 25,
             "live FITS directory did not select its middle plane" );

    rewritePixel( active, 28 );
    require( std::filesystem::last_write_time( key ) == directoryWriteTime,
             "in-place FITS modification unexpectedly changed the directory timestamp" );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 1 && directory.pixel( 5 ) == 28,
             "live FITS directory did not reload the selected plane after an in-place write" );
    require( directory.update() == RTIMVIMAGE_NOUPDATE, "reloaded FITS directory plane kept reporting updates" );
    rewritePixel( last, 38 );
    require( directory.update() == RTIMVIMAGE_NOUPDATE, "an offscreen write refreshed the displayed FITS plane" );

    const auto replacement = root.filePath( "replacement.fits" );
    writeImage( replacement, { 3, 2 }, 40 );
    std::filesystem::last_write_time( replacement.toStdString(), std::filesystem::last_write_time( active ) );
    std::filesystem::rename( replacement.toStdString(), active );
    std::filesystem::last_write_time( key, directoryWriteTime + std::chrono::seconds( 2 ) );
    directory.imageNo( 2 );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 1 && directory.pixel( 5 ) == 45 &&
                 directory.fitsPath() == active,
             "replacing the active FITS file did not refresh the selected index" );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 2 && directory.pixel( 5 ) == 38,
             "a directory reload discarded a queued plane change or missed a write to that plane" );

    require( std::filesystem::remove( last ), "could not remove the last FITS plane" );
    std::filesystem::last_write_time( key, directoryWriteTime + std::chrono::seconds( 4 ) );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.nz() == 2 && directory.imageNo() == 1 &&
                 directory.pixel( 5 ) == 45,
             "shrinking the FITS directory did not clamp to the last plane" );
    require( directory.update() == RTIMVIMAGE_NOUPDATE, "shrinking the FITS directory left a spurious queued update" );

    require( root.rename( "live", "moved" ), "could not move the live FITS fixture" );
    require( directory.update() == RTIMVIMAGE_NOUPDATE && !directory.valid(), "missing FITS directory remained valid" );
    require( root.rename( "moved", "live" ), "could not restore the live FITS fixture" );
    directory.imageTimerout();
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 1 && directory.pixel( 5 ) == 45,
             "reconnecting to the FITS directory did not preserve the selected plane" );

    writeImage( root.filePath( "live/0.fits" ), { 3, 2 }, 50 );
    std::filesystem::last_write_time( key, directoryWriteTime + std::chrono::seconds( 6 ) );
    require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.nz() == 3 && directory.imageNo() == 1 &&
                 directory.pixel( 5 ) == 15,
             "inserting an earlier FITS file did not preserve the numeric plane index" );
}

} // namespace

/// Verify that the readers reject unsupported axes and retain 2D and cube behavior.
int main( int argc,   /**< [in] Command-line argument count. */
          char **argv /**< [in] Command-line arguments for Qt. */
)
{
    QCoreApplication application( argc, argv );
    try
    {
        QTemporaryDir fixtures;
        require( fixtures.isValid(), "could not create the FITS fixture directory" );
        QDir root( fixtures.path() );
        require( root.mkdir( "valid" ) && root.mkdir( "invalid" ) && root.mkdir( "single" ),
                 "could not create fixture subdirectories" );
        const auto cubePath = fixtures.filePath( "valid/a-cube.fits" );
        const auto imagePath = fixtures.filePath( "valid/b-image.fits" );
        writeImage( cubePath, { 3, 2, 3 } );
        writeImage( imagePath, { 3, 2 } );
        const auto fourAxes = fixtures.filePath( "invalid/a-four.fits" );
        const auto oneAxis = fixtures.filePath( "invalid/b-one.fits" );
        writeImage( fourAxes, { 3, 2, 2, 2 } );
        writeImage( oneAxis, { 6 } );

        std::mutex access;
        for( const auto &path : { fourAxes, oneAxis } )
        {
            fitsImage image( &access );
            image.imageKey( path.toStdString() );
            require( !image.valid() && image.update() == RTIMVIMAGE_NOUPDATE, "unsupported image axes were accepted" );
        }

        fitsImage cube( &access );
        cube.imageKey( cubePath.toStdString() );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.valid() && cube.nz() == 3 && cube.pixel( 5 ) == 6,
                 "first cube plane did not load" );
        cube.imageNo( 1 );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.pixel( 5 ) == 12,
                 "second cube plane used a wrong offset" );

        cube.deltaImageNo( -10 );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.imageNo() == 0, "large negative step did not wrap" );
        cube.deltaImageNo( 1 );
        cube.deltaImageNo( 1 );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.imageNo() == 2, "queued cube steps did not accumulate" );
        cube.deltaImageNo( std::numeric_limits<int32_t>::min() );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.imageNo() == 0, "minimum signed step did not wrap" );

        for( const auto &name : { "image.FITS", "image.fit", "image.FitS" } )
        {
            const auto path = fixtures.filePath( name );
            writeImage( path, { 2, 2 } );
            fitsImage image( &access );
            require( image.imageKey( path.toStdString() ) == 0 && image.update() == RTIMVIMAGE_IMUPDATE &&
                         image.pixel( 3 ) == 4,
                     "valid FITS suffix did not load" );

            image.imageTimeout( 1 );
            require( QFile::remove( path ), "could not remove the live FITS fixture" );
            require( image.update() == RTIMVIMAGE_NOUPDATE && !image.valid(), "removed FITS file remained attached" );
            writeImage( path, { 2, 3 } );
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 1 );
            while( !image.valid() && std::chrono::steady_clock::now() < deadline )
            {
                std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
                application.processEvents();
            }
            require( image.update() == RTIMVIMAGE_IMUPDATE && image.valid() && image.ny() == 3 && image.pixel( 5 ) == 6,
                     "recreated FITS file was not reloaded" );
        }

        writeImage( fixtures.filePath( "single/frame.fits" ), { 2, 2 } );
        fitsDirectory single( &access );
        single.imageKey( fixtures.filePath( "single/" ).toStdString() );
        require( single.update() == RTIMVIMAGE_IMUPDATE && single.valid() && single.imageNo() == 0 &&
                     single.pixel( 3 ) == 4,
                 "single-file directory did not display its first frame" );
        require( single.update() == RTIMVIMAGE_NOUPDATE, "single-file directory reported an unchanged frame" );
        require( root.rename( "single", "retired" ), "could not move the live FITS directory" );
        require( single.update() == RTIMVIMAGE_NOUPDATE && !single.valid(),
                 "removed FITS directory remained attached" );

        fitsDirectory directory( &access );
        directory.imageKey( fixtures.filePath( "valid/" ).toStdString() );
        require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.valid() && directory.pixel( 5 ) == 6,
                 "directory did not load the first plane of its first FITS file" );
        require( directory.update() == RTIMVIMAGE_NOUPDATE, "multi-file directory reported an unchanged first frame" );
        directory.imageNo( 1 );
        require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 1 && directory.pixel( 5 ) == 6,
                 "directory did not load its two-dimensional FITS file" );
        directory.imageNo( 1 );
        require( directory.update() == RTIMVIMAGE_NOUPDATE && directory.update() == RTIMVIMAGE_NOUPDATE,
                 "paused directory reported an unchanged frame" );
        directory.incImageNo();
        require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.imageNo() == 0,
                 "directory did not load a new frame after a pause" );

        testDirectoryReloads( root, access );

        fitsDirectory unsupported( &access );
        unsupported.imageKey( fixtures.filePath( "invalid/" ).toStdString() );
        require( unsupported.update() == RTIMVIMAGE_NOUPDATE && !unsupported.valid(),
                 "directory accepted an image with unsupported axes" );
    }
    catch( const std::exception &error )
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
