/** \file rtimvFitsDimensions_test.cpp
 * \brief Exercise supported and unsupported FITS axes through both image sources.
 */

#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>

#include <functional>
#include <iostream>
#include <mutex>
#include <numeric>
#include <stdexcept>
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
void writeImage( const QString &path,   /**< [in] Path for the new fixture. */
                 std::vector<long> axes /**< [in] FITS axes in storage order. */
)
{
    const auto count = std::accumulate( axes.begin(), axes.end(), 1L, std::multiplies<long>{} );
    std::vector<float> pixels( static_cast<size_t>( count ) );
    std::iota( pixels.begin(), pixels.end(), 1.0f );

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
        require( root.mkdir( "valid" ) && root.mkdir( "invalid" ), "could not create fixture subdirectories" );
        const auto cubePath = fixtures.filePath( "valid/a-cube.fits" );
        const auto imagePath = fixtures.filePath( "valid/b-image.fits" );
        writeImage( cubePath, { 3, 2, 2 } );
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
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.valid() && cube.nz() == 2 && cube.pixel( 5 ) == 6,
                 "first cube plane did not load" );
        cube.imageNo( 1 );
        require( cube.update() == RTIMVIMAGE_IMUPDATE && cube.pixel( 5 ) == 12,
                 "second cube plane used a wrong offset" );

        fitsDirectory directory( &access );
        directory.imageKey( fixtures.filePath( "valid/" ).toStdString() );
        require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.valid() && directory.pixel( 5 ) == 6,
                 "directory did not load the first plane of its first FITS file" );
        directory.imageNo( 1 );
        require( directory.update() == RTIMVIMAGE_IMUPDATE && directory.pixel( 5 ) == 6,
                 "directory did not load its two-dimensional FITS file" );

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
