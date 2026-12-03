/** \file fitsImage.cpp
 * \brief Read and display FITS images and cubes.
 */

#include "fitsImage.hpp"
#include "fitsImageDimensions.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <limits>
#include <new>
#include <utility>
#include <mx/ioutils/fileUtils.hpp>
#include <unistd.h>

rtimv::fitsImageDimensions rtimv::readFitsImageDimensions( fitsfile *file, int axisCount, bool firstPlane, int &status )
{
    fitsImageDimensions result;
    if( axisCount < 2 || axisCount > static_cast<int>( result.m_lastPixel.size() ) )
    {
        return {};
    }

    fits_get_img_size( file, axisCount, result.m_lastPixel.data(), &status );
    const auto [width, height, planes] = result.m_lastPixel;
    if( status || width <= 0 || height <= 0 || planes <= 0 || !std::in_range<int>( width ) ||
        !std::in_range<int>( height ) || !std::in_range<uint32_t>( planes ) )
    {
        return {};
    }

    const auto framePixels = static_cast<uint64_t>( width ) * height;
    // Qt dimensions and the per-frame processing code use signed int indices.
    if( framePixels > static_cast<uint64_t>( std::numeric_limits<int>::max() ) )
    {
        return {};
    }

    if( firstPlane )
    {
        result.m_lastPixel[2] = 1;
    }

    const uint64_t pixels = framePixels * result.m_lastPixel[2];
    if( pixels > static_cast<uint64_t>( std::numeric_limits<std::ptrdiff_t>::max() ) / sizeof( float ) )
    {
        return {};
    }

    result.m_pixelCount = static_cast<size_t>( pixels );
    return result;
}

uint32_t rtimv::fitsPlaneAfterStep( uint32_t plane, uint32_t planeCount, int32_t step )
{
    if( planeCount == 0 )
    {
        return 0;
    }

    const auto wrapped = ( static_cast<int64_t>( plane ) + step ) % planeCount;
    return static_cast<uint32_t>( wrapped < 0 ? wrapped + planeCount : wrapped );
}

fitsImage::fitsImage( std::mutex *mut ) : rtimvImage( mut )
{
    connect( &m_timer, SIGNAL( timeout() ), this, SLOT( imageTimerout() ) );
}

bool fitsImage::isFitsPath( std::string_view path )
{
    const auto hasSuffix = [path]( std::string_view suffix )
    {
        return path.size() > suffix.size() &&
               std::equal( suffix.rbegin(),
                           suffix.rend(),
                           path.rbegin(),
                           []( char expected, unsigned char actual ) { return std::tolower( actual ) == expected; } );
    };
    return hasSuffix( ".fit" ) || hasSuffix( ".fits" );
}

int fitsImage::imageKey( const std::string &sn )
{
    if( !isFitsPath( sn ) )
    {
        std::cerr << sn << " does not end in '.fit' or '.fits'.\n";
        return -1;
    }

    m_imagePath = sn;
    imageTimerout();

    return 0;
}

std::string fitsImage::imageKey()
{
    return m_imagePath;
}

std::string fitsImage::imageName()
{
    return mx::ioutils::pathStem( m_imagePath );
}

void fitsImage::imageTimeout( int to )
{
    m_imageTimeout = to;
}

int fitsImage::imageTimeout()
{
    return m_imageTimeout;
}

void fitsImage::timeout( int to )
{
    m_timeout = to;
}

uint32_t fitsImage::nx()
{
    return m_nx;
}

uint32_t fitsImage::ny()
{
    return m_ny;
}

uint32_t fitsImage::nz()
{
    return m_nz;
}

uint32_t fitsImage::imageNo()
{
    return m_imageNo;
}

void fitsImage::imageNo( uint32_t ino )
{
    m_nextImageNo = m_nz ? std::min( ino, m_nz - 1 ) : 0;
}

void fitsImage::incImageNo()
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_imageNo, m_nz, 1 );
}

void fitsImage::decImageNo()
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_imageNo, m_nz, -1 );
}

void fitsImage::deltaImageNo( int32_t dino )
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_nextImageNo, m_nz, dino );
}

double fitsImage::imageTime()
{
    return m_lastImageTime;
}

void fitsImage::imageTimerout()
{
    m_timer.stop();
    imConnect();

    if( !m_imageFound )
    {
        m_timer.start( m_imageTimeout );
    }
}

int fitsImage::readImage()
{
    /// The cfitsio data structure
    fitsfile *fptr{ nullptr };

    int fstatus = 0;

    fits_open_file( &fptr, m_imagePath.c_str(), READONLY, &fstatus );

    if( fstatus )
    {
        // we try again 100 ms later in case this was a rewrite of the existing file
        mx::sys::milliSleep( 100 );
        fstatus = 0;
        fits_open_file( &fptr, m_imagePath.c_str(), READONLY, &fstatus );

        if( fstatus )
        {
            if( m_reported == m_reportThresh )
            {
                std::cerr << "rtimv: " << m_imagePath << " not found.\n";
            }
            ++m_reported;
            return -1;
        }
    }

    /// The dimensions of the image (1D, 2D, 3D etc)
    int naxis;

    fits_get_img_dim( fptr, &naxis, &fstatus );
    if( fstatus )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: error getting number of axes in file " << m_imagePath << "\n";
        }
        ++m_reported;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }

    int bitpix;
    fits_get_img_type( fptr, &bitpix, &fstatus );
    if( fstatus )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: error getting data type in file " << m_imagePath << "\n";
        }
        ++m_reported;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }

    const size_t typeSize = static_cast<size_t>( bitpix < 0 ? -bitpix : bitpix ) / 8;
    if( typeSize == 0 )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: unsupported data type in file " << m_imagePath << "\n";
        }
        ++m_reported;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }

    auto dimensions = rtimv::readFitsImageDimensions( fptr, naxis, false, fstatus );
    if( dimensions.m_pixelCount == 0 )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: error getting dimensions in file " << m_imagePath << "\n";
        }
        ++m_reported;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }

    std::unique_ptr<float[]> replacement;
    if( !m_data || static_cast<size_t>( m_nx ) * m_ny * m_nz != dimensions.m_pixelCount )
    {
        replacement.reset( new( std::nothrow ) float[dimensions.m_pixelCount] );
        if( !replacement )
        {
            fits_close_file( fptr, &fstatus );
            return -1;
        }
    }

    long fpix[]{ 1, 1, 1 };
    long inc[]{ 1, 1, 1 };
    int anynul;
    fits_read_subset( fptr,
                      TFLOAT,
                      fpix,
                      dimensions.m_lastPixel.data(),
                      inc,
                      nullptr,
                      replacement ? replacement.get() : m_data.get(),
                      &anynul,
                      &fstatus );

    if( fstatus )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: error reading data from " << m_imagePath << "\n";
        }
        ++m_reported;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }

    fits_close_file( fptr, &fstatus );

    if( fstatus )
    {
        if( m_reported == m_reportThresh )
        {
            std::cerr << "rtimv: error closing file " << m_imagePath << "\n";
        }
        ++m_reported;

        return -1;
    }

    if( m_reported >= m_reportThresh )
    {
        std::cerr << "rtimv: " << m_imagePath << " found and read.\n";
    }

    m_reported = 0;

    if( replacement )
    {
        m_data = std::move( replacement );
    }
    m_nx = static_cast<uint32_t>( dimensions.m_lastPixel[0] );
    m_ny = static_cast<uint32_t>( dimensions.m_lastPixel[1] );
    m_nz = static_cast<uint32_t>( dimensions.m_lastPixel[2] );
    m_typeSize = typeSize;
    pixget = getPixPointer<IMAGESTRUCT_FLOAT>();

    // Keep the displayed and requested planes in range after a file replacement.
    m_imageNo = std::min( m_imageNo, m_nz - 1 );
    m_nextImageNo = std::min( m_nextImageNo, m_nz - 1 );
    m_currData = m_data.get() + static_cast<size_t>( m_imageNo ) * m_nx * m_ny;

    return 0;
}

void fitsImage::imConnect()
{
    m_imageFound = 0;
    m_imageUpdated = false;

    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time( m_imagePath, error );
    if( error || readImage() < 0 )
    {
        return;
    }

    m_imageFound = 1;

    m_lastWriteTime = writeTime;

    emit connected();
}

int fitsImage::update()
{
    if( !m_imageFound )
        return RTIMVIMAGE_NOUPDATE;

    // First time through after connect
    if( !m_imageUpdated )
    {
        m_imageUpdated = true;

        return RTIMVIMAGE_IMUPDATE;
    }

    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time( m_imagePath, error );
    if( error )
    {
        detach();
        return RTIMVIMAGE_NOUPDATE;
    }

    if( m_lastWriteTime != writeTime )
    {
        if( readImage() < 0 )
        {
            detach();
            return RTIMVIMAGE_NOUPDATE;
        }

        m_lastWriteTime = writeTime;
        return RTIMVIMAGE_IMUPDATE;
    }

    if( m_nextImageNo != m_imageNo )
    {
        if( m_nextImageNo >= m_nz )
        {
            m_nextImageNo = m_imageNo;
            return RTIMVIMAGE_NOUPDATE;
        }
        m_imageNo = m_nextImageNo;
        m_currData = m_data.get() + static_cast<size_t>( m_imageNo ) * m_nx * m_ny;
        return RTIMVIMAGE_IMUPDATE;
    }

    return RTIMVIMAGE_NOUPDATE;
}

void fitsImage::detach()
{
    m_data.reset();
    m_currData = nullptr;

    m_imageFound = 0;

    // Start checking for the file
    m_timer.start( m_imageTimeout );

    return;
}

bool fitsImage::valid()
{
    if( m_imageFound && m_data )
        return true;

    return false;
}

void fitsImage::update_fps()
{
}

float fitsImage::pixel( size_t n )
{
    return pixget( m_currData, n );
}

size_t fitsImage::bytesPerPixel()
{
    return m_typeSize;
}

std::vector<std::string> fitsImage::info()
{
    std::vector<std::string> info = rtimvImage::info();
    info.push_back( std::string( "path: " ) + imageKey() );

    return info;
}
