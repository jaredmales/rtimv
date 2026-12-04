/** \file fitsDirectory.cpp
 * \brief Read a directory of FITS files as an image cube.
 */

#include "fitsDirectory.hpp"
#include "fitsImageDimensions.hpp"

#include <algorithm>
#include <iostream>
#include <new>
#include <utility>
#include <mx/ioutils/fileUtils.hpp>
#include <unistd.h>

fitsDirectory::fitsDirectory( std::mutex *mut ) : rtimvImage( mut )
{
    connect( &m_timer, SIGNAL( timeout() ), this, SLOT( imageTimerout() ) );
}

int fitsDirectory::imageKey( const std::string &sn )
{
    if( m_dirPath != sn )
    {
        m_imageNo = 0;
        m_nextImageNo = 0;
    }
    m_dirPath = sn;

    imageTimerout();

    return 0;
}

std::string fitsDirectory::imageKey()
{
    return m_dirPath;
}

std::string_view fitsDirectory::fitsPath() const
{
    if( !m_imageFound || !m_data || m_imageNo >= m_fileList.size() )
    {
        return {};
    }

    return m_fileList[m_imageNo];
}

std::string fitsDirectory::imageName()
{
    /*if( m_fileList.size() == 0 )
    {
        return "";
    }

    return mx::ioutils::pathStem( m_fileList[m_imageNo] );*/

    return m_dirPath + "*.fits";
}

void fitsDirectory::imageTimeout( int to )
{
    m_imageTimeout = to;
}

int fitsDirectory::imageTimeout()
{
    return m_imageTimeout;
}

void fitsDirectory::timeout( int to )
{
    m_timeout = to;
}

uint32_t fitsDirectory::nx()
{
    return m_nx;
}

uint32_t fitsDirectory::ny()
{
    return m_ny;
}

uint32_t fitsDirectory::nz()
{
    return m_fileList.size();
}

bool fitsDirectory::defaultCubeMode()
{
    return true;
}

uint32_t fitsDirectory::imageNo()
{
    return m_imageNo;
}

void fitsDirectory::imageNo( uint32_t ino )
{
    const auto planes = nz();
    m_nextImageNo = planes ? std::min( ino, planes - 1 ) : 0;
}

void fitsDirectory::incImageNo()
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_imageNo, nz(), 1 );
}

void fitsDirectory::decImageNo()
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_imageNo, nz(), -1 );
}

void fitsDirectory::deltaImageNo( int32_t dino )
{
    m_nextImageNo = rtimv::fitsPlaneAfterStep( m_nextImageNo, nz(), dino );
}

double fitsDirectory::imageTime()
{
    return m_lastImageTime;
}

void fitsDirectory::imageTimerout()
{
    m_timer.stop();
    imConnect();

    if( !m_imageFound )
    {
        m_timer.start( m_imageTimeout );
    }
}

int fitsDirectory::readImage( size_t imno )
{
    if( imno >= m_fileList.size() )
        return -1;

    return readImageFile( m_fileList[imno] );
}

int fitsDirectory::readImageFile( const std::string &path )
{
    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time( path, error );
    if( error )
        return -1;

    /// The cfitsio data structure
    fitsfile *fptr{ nullptr };

    int fstatus = 0;

    fits_open_file( &fptr, path.c_str(), READONLY, &fstatus );

    if( fstatus )
    {
        if( !m_reported )
            std::cerr << "rtimv: " << path << " not found.\n";
        m_reported = true;
        return -1;
    }
    m_reported = false;

    /// The dimensions of the image (1D, 2D, 3D etc)
    int naxis;

    fits_get_img_dim( fptr, &naxis, &fstatus );
    if( fstatus )
    {
        if( !m_reported )
            std::cerr << "rtimv: error getting number of axes in file " << path << "\n";
        m_reported = true;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }
    m_reported = false;

    int bitpix;
    fits_get_img_type( fptr, &bitpix, &fstatus );
    if( fstatus )
    {
        if( !m_reported )
            std::cerr << "rtimv: error getting data type in file " << path << "\n";
        m_reported = true;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }
    m_reported = false;

    const size_t typeSize = static_cast<size_t>( bitpix < 0 ? -bitpix : bitpix ) / 8;
    if( typeSize == 0 )
    {
        if( !m_reported )
            std::cerr << "rtimv: unsupported data type in file " << path << "\n";
        m_reported = true;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }
    auto dimensions = rtimv::readFitsImageDimensions( fptr, naxis, true, fstatus );
    if( dimensions.m_pixelCount == 0 )
    {
        if( !m_reported )
            std::cerr << "rtimv: error getting dimensions in file " << path << "\n";
        m_reported = true;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }
    m_reported = false;

    std::unique_ptr<float[]> replacement;
    if( !m_data || static_cast<size_t>( m_nx ) * m_ny != dimensions.m_pixelCount )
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
        if( !m_reported )
            std::cerr << "rtimv: error reading data from " << path << "\n";
        m_reported = true;

        fstatus = 0;
        fits_close_file( fptr, &fstatus );

        return -1;
    }
    m_reported = false;

    fits_close_file( fptr, &fstatus );

    if( fstatus )
    {
        if( !m_reported )
            std::cerr << "rtimv: error closing file " << path << "\n";
        m_reported = true;

        return -1;
    }
    m_reported = false;

    if( replacement )
    {
        m_data = std::move( replacement );
    }
    m_nx = static_cast<uint32_t>( dimensions.m_lastPixel[0] );
    m_ny = static_cast<uint32_t>( dimensions.m_lastPixel[1] );
    m_typeSize = typeSize;
    pixget = getPixPointer<IMAGESTRUCT_FLOAT>();
    m_lastPlaneWriteTime = writeTime;

    return 0;
}

bool fitsDirectory::reloadDirectory( std::filesystem::file_time_type writeTime )
{
    std::error_code error;
    const auto directory = std::filesystem::absolute( m_dirPath, error );
    std::vector<std::string> files;
    mx::error_t errc = mx::ioutils::getFileNames( files, error ? m_dirPath : directory.string(), "", "", ".fits" );

    if( errc != mx::error_t::noerror )
    {
        mx::error_report<mx::verbose::vvv>( errc );
        return false;
    }

    if( files.empty() )
    {
        return false;
    }

    const auto lastPlane = files.size() - 1;
    const auto plane = std::min<size_t>( m_imageNo, lastPlane );
    if( readImageFile( files[plane] ) < 0 )
    {
        return false;
    }

    m_fileList = std::move( files );
    m_imageNo = plane;
    m_nextImageNo = std::min<size_t>( m_nextImageNo, lastPlane );
    m_lastDirectoryWriteTime = writeTime;
    return true;
}

void fitsDirectory::imConnect()
{
    m_imageFound = false;
    m_imageUpdated = false;

    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time( m_dirPath, error );
    if( error || !reloadDirectory( writeTime ) )
    {
        return;
    }

    m_imageFound = true;
    emit connected();
}

int fitsDirectory::update()
{
    if( !m_imageFound )
        return RTIMVIMAGE_NOUPDATE;

    if( !m_imageUpdated )
    {
        m_imageUpdated = true;
        return RTIMVIMAGE_IMUPDATE;
    }

    std::error_code error;
    const auto directoryWriteTime = std::filesystem::last_write_time( m_dirPath, error );
    if( error )
    {
        detach();
        return RTIMVIMAGE_NOUPDATE;
    }

    if( m_lastDirectoryWriteTime != directoryWriteTime )
    {
        if( !reloadDirectory( directoryWriteTime ) )
        {
            detach();
            return RTIMVIMAGE_NOUPDATE;
        }
        return RTIMVIMAGE_IMUPDATE;
    }

    const auto planeWriteTime = std::filesystem::last_write_time( m_fileList[m_imageNo], error );
    if( error )
    {
        detach();
        return RTIMVIMAGE_NOUPDATE;
    }

    const bool planeChanged = m_lastPlaneWriteTime != planeWriteTime;
    if( !planeChanged && m_nextImageNo == m_imageNo )
        return RTIMVIMAGE_NOUPDATE;

    // As with a single-file cube, refresh the displayed plane before applying any queued step.
    const auto plane = planeChanged ? m_imageNo : m_nextImageNo;
    if( readImage( plane ) < 0 )
    {
        detach();
        return RTIMVIMAGE_NOUPDATE;
    }

    m_imageNo = plane;
    return RTIMVIMAGE_IMUPDATE;
}

void fitsDirectory::detach()
{
    m_data.reset();

    m_imageFound = false;

    // Start checking for the file
    m_timer.start( m_imageTimeout );

    return;
}

bool fitsDirectory::valid()
{
    if( m_imageFound && m_data )
        return true;

    return false;
}

float fitsDirectory::fpsEst()
{
    return m_fpsEst;
}

void fitsDirectory::update_fps()
{
}

float fitsDirectory::pixel( size_t n )
{
    return pixget( m_data.get(), n );
}

size_t fitsDirectory::bytesPerPixel()
{
    return m_typeSize;
}

std::vector<std::string> fitsDirectory::info()
{
    std::vector<std::string> info = rtimvImage::info();
    info.push_back( std::string( "path: " ) + imageKey() );

    return info;
}
