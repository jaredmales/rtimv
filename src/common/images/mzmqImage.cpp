/** \file mzmqImage.cpp
 * \brief Receive and display ImageStreamIO frames over milkzmq.
 */

#include "mzmqImage.hpp"

#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>
#include <mx/sys/timeUtils.hpp>
#include <xrif/xrif.h>

namespace
{

// The milkzmq messager format:
/*
 *  0-127    image stream name
 *  128      data type code (uint8_t)
 *  129-141  size 0 (uint32_t)

 */
constexpr size_t headerSize = 256; ///< total size in bytes of the header,  gives room to grow!

constexpr size_t nameSize = 128;                                 ///< The size of the name field.
constexpr size_t typeOffset = nameSize;                          ///< Start of data type field
constexpr size_t size0Offset = typeOffset + sizeof( uint8_t );   ///< start of size0 field
constexpr size_t size1Offset = size0Offset + sizeof( uint32_t ); ///< start of size1 field
constexpr size_t cnt0Offset = size1Offset + sizeof( uint32_t );
constexpr size_t tv_secOffset = cnt0Offset + sizeof( uint64_t );
constexpr size_t tv_nsecOffset = tv_secOffset + sizeof( uint64_t );
constexpr size_t xrifDifferenceOffset =
    tv_nsecOffset + sizeof( uint64_t ); ///< The XRIF encoding differencing method.  Generally must be PIXEL.
constexpr size_t xrifReorderOffset = xrifDifferenceOffset + sizeof( int16_t ); ///< The XRIF encoding reordering method.
constexpr size_t xrifCompressOffset = xrifReorderOffset + sizeof( int16_t ); ///< The XRIF encoding compression method.
constexpr size_t xrifSizeOffset = xrifCompressOffset + sizeof( int16_t );    ///< The size of the compressed data.

constexpr size_t endOfHeader = xrifSizeOffset + sizeof( uint32_t ); ///< The current end of the header.
constexpr size_t imageOffset = headerSize;

static_assert( endOfHeader <= imageOffset, "Header fields sum to larger than reserved headerSize" );

/// Read an unaligned value from the milkzmq header in its native byte order.
template <typename T>
T readHeaderValue( const char *header, /**< [in] Header with at least endOfHeader bytes. */
                   size_t offset       /**< [in] Offset of a complete field of type T. */
)
{
    T value;
    std::memcpy( &value, header + offset, sizeof( T ) );
    return value;
}

/// XRIF settings that determine how a frame is decoded.
struct frameFormat
{
    uint32_t m_width;      ///< Pixel width.
    uint32_t m_height;     ///< Pixel height.
    uint8_t m_type;        ///< Pixel type code.
    int16_t m_difference;  ///< XRIF differencing method.
    int16_t m_reorder;     ///< XRIF reordering method.
    int16_t m_compression; ///< XRIF compression method.

    /// Compare all decoder settings when deciding whether to reuse a decoder.
    bool operator==( const frameFormat &other /**< [in] Other decoder settings. */ ) const = default;
};

using pixelAccessor = float ( * )( void *, size_t );

/// Select the pixel accessor for a supported scalar XRIF type.
pixelAccessor accessorForType( uint8_t type /**< [in] Frame pixel type code. */ )
{
    switch( type )
    {
    case XRIF_TYPECODE_UINT8:
        return getPixPointer<IMAGESTRUCT_UINT8>();
    case XRIF_TYPECODE_INT8:
        return getPixPointer<IMAGESTRUCT_INT8>();
    case XRIF_TYPECODE_UINT16:
        return getPixPointer<IMAGESTRUCT_UINT16>();
    case XRIF_TYPECODE_INT16:
        return getPixPointer<IMAGESTRUCT_INT16>();
    case XRIF_TYPECODE_UINT32:
        return getPixPointer<IMAGESTRUCT_UINT32>();
    case XRIF_TYPECODE_INT32:
        return getPixPointer<IMAGESTRUCT_INT32>();
    case XRIF_TYPECODE_UINT64:
        return getPixPointer<IMAGESTRUCT_UINT64>();
    case XRIF_TYPECODE_INT64:
        return getPixPointer<IMAGESTRUCT_INT64>();
    case XRIF_TYPECODE_FLOAT:
        return getPixPointer<IMAGESTRUCT_FLOAT>();
    case XRIF_TYPECODE_DOUBLE:
        return getPixPointer<IMAGESTRUCT_DOUBLE>();
    default:
        return nullptr;
    }
}

} // namespace

mzmqImage::mzmqImage( std::mutex *mut ) : rtimvImage( mut )
{
}

mzmqImage::~mzmqImage()
{
    m_timeToDie = true;

    if( m_thread.joinable() )
    {
        m_zmqContext.shutdown();
        m_thread.join();
    }
}

int mzmqImage::imageKey( const std::string &sn )
{
    if( m_thread.joinable() )
    {
        return -1;
    }

    m_imageKey = sn;

    size_t ats = sn.find( '@' );

    if( ats != std::string::npos )
    {
        if( ats == 0 )
        {
            std::cerr << "No image name in mzmq image key: " << sn << "\n";
            return -1;
        }

        m_imageName = sn.substr( 0, ats );

        size_t pcol = sn.find( ':', ats );

        if( pcol != std::string::npos )
        {
            if( pcol > ats + 1 )
                m_server = sn.substr( ats + 1, pcol - ats - 1 );

            if( sn.size() > pcol + 1 )
                m_port = std::stoi( sn.substr( pcol + 1, sn.size() - pcol - 1 ) );
        }
        else
        {
            if( sn.size() > ats + 1 )
                m_server = sn.substr( ats + 1, sn.size() - ats - 1 );
        }
    }
    else
    {
        size_t pcol = sn.find( ':' );

        if( pcol == 0 )
        {
            std::cerr << "No image name in mzmq image key: " << sn << "\n";
            return -1;
        }

        if( pcol == std::string::npos )
        {
            m_imageName = sn;
        }
        else
        {
            m_imageName = sn.substr( 0, pcol );
            if( sn.size() > pcol + 1 )
                m_port = std::stoi( sn.substr( pcol + 1, sn.size() - pcol - 1 ) );
        }
    }

    return imageThreadStart();
}

std::string mzmqImage::imageKey()
{
    return m_imageName + "@" + m_server + ":" + std::to_string( m_port );
}

std::string mzmqImage::imageName()
{
    return m_imageName;
}

void mzmqImage::imageServer( const std::string &server )
{
    if( !m_thread.joinable() )
    {
        m_server = server;
    }
}

void mzmqImage::imagePort( int port )
{
    if( !m_thread.joinable() )
    {
        m_port = port;
    }
}

void mzmqImage::timeout( int to )
{
    m_timeout = to;
}

uint32_t mzmqImage::nx()
{
    return m_nx;
}

uint32_t mzmqImage::ny()
{
    return m_ny;
}

uint32_t mzmqImage::nz()
{
    return 1;
}

uint32_t mzmqImage::imageNo()
{
    return 0;
}

double mzmqImage::imageTime()
{
    return m_imageTime;
}

void mzmqImage::internal_imageThreadStart( mzmqImage *mi )
{
    try
    {
        mi->imageThreadExec();
    }
    catch( const std::exception &error )
    {
        if( !mi->m_timeToDie )
        {
            std::cerr << "milkzmq receiver for " << mi->m_imageName << " stopped: " << error.what() << '\n';
        }
    }
    mi->detach();
}

int mzmqImage::imageThreadStart()
{
    if( m_thread.joinable() )
    {
        return -1;
    }

    try
    {
        m_thread = std::thread( internal_imageThreadStart, this );
    }
    catch( const std::exception &e )
    {
        std::cerr << std::string( "exception in image thread startup: " ) + e.what() << " " << __FILE__ << " "
                  << __LINE__ << "\n";
        return -1;
    }
    catch( ... )
    {
        std::cerr << "unknown exception in image thread startup " << __FILE__ << " " << __LINE__ << "\n";
        return -1;
    }

    if( !m_thread.joinable() )
    {
        std::cerr << "image thread did not start " << __FILE__ << " " << __LINE__ << "\n";
        return -1;
    }

    return 0;
}

void mzmqImage::imageThreadExec()
{
    std::string srvstr = "tcp://" + m_server + ":" + std::to_string( m_port );

    std::cerr << "Beginning receive at " + srvstr + " for " + m_imageName << "\n";

    std::unique_ptr<xrif_handle, decltype( &xrif_delete )> decoder( nullptr, xrif_delete );
    std::optional<frameFormat> decoderFormat;

    // Outer loop, which will periodically refresh the subscription if needed.
    while( !m_timeToDie )
    {
        zmq::socket_t subscriber( m_zmqContext, ZMQ_CLIENT );

#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
        subscriber.set( zmq::sockopt::rcvtimeo, 1000 );
        subscriber.set( zmq::sockopt::linger, 0 );
#else
        subscriber.setsockopt( ZMQ_RCVTIMEO, 1000 );
        subscriber.setsockopt( ZMQ_LINGER, 0 );
#endif

        subscriber.connect( srvstr );

        zmq::message_t request( m_imageName.data(), m_imageName.size() );

#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
        subscriber.send( request, zmq::send_flags::none );
#else
        subscriber.send( request );
#endif
        bool reconnect = false;

        bool first = true;
        bool connected = false;

#ifdef MZMQ_FPS_MONITORING
        int Nrecvd = 100;
        double t0 = 0, t1;
#endif

        while( !m_timeToDie && !reconnect ) // Inner loop waits for each new image and processes it as it comes in.
        {
            zmq::message_t msg;

#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 7, 0 ) )
            zmq::recv_result_t recvd;
#elif ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
            zmq::detail::recv_result_t recvd;
#else
            size_t recvd;
#endif

            try
            {
#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
                recvd = subscriber.recv( msg );
#else
                recvd = subscriber.recv( &msg );
#endif
            }
            catch( ... )
            {
                if( m_timeToDie )
                    break; // This will true be if signaled during shutdown
                // otherwise, this is an error
                throw;
            }

#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
            if( !recvd )
            {
                if( zmq_errno() == EAGAIN ) // If we timed out, just re-send the request
                {
                    request.rebuild( m_imageName.data(), m_imageName.size() );
                    subscriber.send( request, zmq::send_flags::none );
                    continue;
                }

                if( connected )
                    std::cerr << "Disconnected from " + imageKey() << "\n";
                connected = false;
                reconnect = true;
                break;
            }
#else
            if( recvd == 0 )
            {
                if( zmq_errno() == EAGAIN ) // If we timed out, just re-send the request
                {
                    request.rebuild( m_imageName.data(), m_imageName.size() );
                    subscriber.send( request );
                    continue;
                }

                if( connected )
                    std::cerr << "Disconnected from " + imageKey() << "\n";
                connected = false;
                reconnect = true;
                break;
            }
#endif

            if( msg.size() <= headerSize ) // If we don't get enough data, we reconnect to the server.
            {
                mx::sys::sleep( 1 ); // Give server time to finish its shutdown.
                reconnect = true;
                continue;
            }

            const auto *header = static_cast<const char *>( msg.data() );
            const frameFormat format{ readHeaderValue<uint32_t>( header, size0Offset ),
                                      readHeaderValue<uint32_t>( header, size1Offset ),
                                      readHeaderValue<uint8_t>( header, typeOffset ),
                                      readHeaderValue<int16_t>( header, xrifDifferenceOffset ),
                                      readHeaderValue<int16_t>( header, xrifReorderOffset ),
                                      readHeaderValue<int16_t>( header, xrifCompressOffset ) };
            const size_t compressedBytes = readHeaderValue<uint32_t>( header, xrifSizeOffset );
            const pixelAccessor accessor = accessorForType( format.m_type );
            const size_t elementBytes = accessor ? xrif_typesize( format.m_type ) : 0;
            const auto seconds = readHeaderValue<uint64_t>( header, tv_secOffset );
            const auto nanoseconds = readHeaderValue<uint64_t>( header, tv_nsecOffset );

            // XRIF's LZ4 path uses signed int for byte counts.
            if( !elementBytes || !format.m_width || !format.m_height || !compressedBytes ||
                compressedBytes > msg.size() - imageOffset ||
                compressedBytes > static_cast<size_t>( std::numeric_limits<int>::max() ) ||
                format.m_width > LZ4_MAX_INPUT_SIZE / elementBytes / format.m_height ||
                !std::in_range<decltype( m_writeTime.tv_sec )>( seconds ) || nanoseconds >= 1000000000 )
            {
                continue;
            }

            const size_t frameBytes = static_cast<size_t>( format.m_width ) * format.m_height * elementBytes;

            if( !decoderFormat || *decoderFormat != format )
            {
                xrif_t handle = nullptr;
                const auto created = xrif_new( &handle );
                std::unique_ptr<xrif_handle, decltype( &xrif_delete )> candidate( handle, xrif_delete );
                if( created != XRIF_NOERROR ||
                    xrif_set_size( handle, format.m_width, format.m_height, 1, 1, format.m_type ) != XRIF_NOERROR ||
                    xrif_set_difference_method( handle, format.m_difference ) != XRIF_NOERROR ||
                    xrif_set_reorder_method( handle, format.m_reorder ) != XRIF_NOERROR ||
                    xrif_set_compress_method( handle, format.m_compression ) != XRIF_NOERROR )
                {
                    continue;
                }

                const auto reorderedBytes = xrif_min_reordered_size( handle );
                if( !reorderedBytes || reorderedBytes > LZ4_MAX_INPUT_SIZE ||
                    ( handle->compress_method == XRIF_COMPRESS_NONE && compressedBytes != reorderedBytes ) ||
                    xrif_allocate( handle ) != XRIF_NOERROR )
                {
                    continue;
                }

                decoder = std::move( candidate );
                decoderFormat = format;
            }

            if( !decoder->raw_buffer || compressedBytes > decoder->raw_buffer_size ||
                frameBytes > decoder->raw_buffer_size ||
                ( decoder->compress_method == XRIF_COMPRESS_NONE &&
                  compressedBytes != xrif_min_reordered_size( decoder.get() ) ) )
            {
                continue;
            }

            std::memcpy( decoder->raw_buffer, header + imageOffset, compressedBytes );
            decoder->compressed_size = compressedBytes;
            if( xrif_decode( decoder.get() ) != XRIF_NOERROR )
            {
                continue;
            }

            { // mutex scope
                std::lock_guard<std::mutex> guard( *m_accessMutex );
                if( m_timeToDie )
                    continue;

                if( !m_data || m_nx != format.m_width || m_ny != format.m_height || m_typeSize != elementBytes )
                {
                    std::unique_ptr<char[]> data( new( std::nothrow ) char[frameBytes] );
                    if( !data )
                        continue;
                    m_data = std::move( data );
                }

                std::memcpy( m_data.get(), decoder->raw_buffer, frameBytes );
                m_nx = format.m_width;
                m_ny = format.m_height;
                m_typeSize = elementBytes;
                pixget = accessor;
                m_cnt0 = readHeaderValue<uint64_t>( header, cnt0Offset );
                m_writeTime.tv_sec = static_cast<decltype( m_writeTime.tv_sec )>( seconds );
                m_writeTime.tv_nsec = static_cast<decltype( m_writeTime.tv_nsec )>( nanoseconds );
                m_imageTime = m_writeTime.tv_sec + static_cast<double>( m_writeTime.tv_nsec ) / 1e9;
                m_imageAttached = true;
            }

            if( first )
            {
                std::cerr << "Connected to " + imageKey() << "\n";
                connected = true;
                first = false;
            }

#ifdef MZMQ_FPS_MONITORING
            if( Nrecvd >= 10 )
            {
                Nrecvd = 0;
                t0 = get_curr_time();
            }
            else
                ++Nrecvd;

            if( Nrecvd >= 10 )
            {
                t1 = get_curr_time() - t0;
                std::cerr << m_imageName << " averaging " << Nrecvd / t1 << " FPS received.\n";
            }
#endif

            // Here is where we can add client-specefic rate control!

            if( m_timeToDie )
                continue;

            request.rebuild( m_imageName.data(), m_imageName.size() );

#if ( CPPZMQ_VERSION >= ZMQ_MAKE_VERSION( 4, 3, 1 ) )
            subscriber.send( request, zmq::send_flags::dontwait );
#else
            subscriber.send( request, ZMQ_DONTWAIT );
#endif

        } // inner loop (image processing)

        subscriber.close(); // close so that unsent messages are dropped.

        detach();

        decoder.reset();
        decoderFormat.reset();

        first = true;
        connected = false;

#ifdef MZMQ_FPS_MONITORING
        Nrecvd = 100;
        t0 = 0;
#endif

        std::cerr << "Disconnected from " + imageKey() << "\n";

    } // outer loop (checking stale connections)

} // mzmqImage::imageThreadExec()

int mzmqImage::update()
{
    std::lock_guard<std::mutex> guard( *m_accessMutex );

    if( !m_imageAttached )
    {
        if( m_age_counter > 1000 / m_timeout )
        {
            m_age_counter = 0;
            m_fps_counter = 0;
            m_fpsEst = 0;
            return RTIMVIMAGE_AGEUPDATE;
        }
        else
        {
            ++m_age_counter;
            return RTIMVIMAGE_NOUPDATE;
        }
    }

    if( m_cnt0 != m_lastCnt0 || m_writeTime.tv_sec != m_lastWriteTime.tv_sec ||
        m_writeTime.tv_nsec != m_lastWriteTime.tv_nsec )
    {
        m_lastCnt0 = m_cnt0;
        m_lastWriteTime = m_writeTime;
        m_age_counter = 0;

        if( m_fps_counter > 1000 / m_timeout )
        {
            update_fps();
            m_fps_counter = 0;
            return RTIMVIMAGE_FPSUPDATE;
        }
        else
        {
            ++m_fps_counter;
            return RTIMVIMAGE_IMUPDATE;
        }
    }
    else
    {
        if( m_age_counter > 250 / m_timeout )
        {
            m_age_counter = 0;
            m_fps_counter = 1000 / m_timeout + 1;
            return RTIMVIMAGE_AGEUPDATE;
        }
        else
        {
            ++m_age_counter;
            ++m_fps_counter;
            return RTIMVIMAGE_NOUPDATE;
        }
    }

    return RTIMVIMAGE_NOUPDATE;
}

void mzmqImage::detach()
{
    std::lock_guard<std::mutex> guard( *m_accessMutex );

    m_imageAttached = false;
    m_data.reset();

    m_lastCnt0 = -1;
}

bool mzmqImage::valid()
{
    return m_imageAttached;
}

float mzmqImage::pixel( size_t n )
{
    return pixget( m_data.get(), n );
}

void mzmqImage::update_fps()
{
    double dftime;

    if( m_fpsTime0 == 0 )
    {
        m_fpsTime0 = m_imageTime;
        m_fpsFrame0 = m_cnt0;
    }

    if( m_imageTime != m_fpsTime0 )
    {
        dftime = m_imageTime - m_fpsTime0;

        if( dftime < 1e-9 )
            return;

        m_fpsEst = (float)( ( m_cnt0 - m_fpsFrame0 ) ) / dftime;

        m_fpsTime0 = m_imageTime;
        m_fpsFrame0 = m_cnt0;
    }
}

float mzmqImage::fpsEst()
{
    return m_fpsEst;
}

size_t mzmqImage::bytesPerPixel()
{
    return m_typeSize;
}

std::vector<std::string> mzmqImage::info()
{
    std::vector<std::string> info = rtimvImage::info();
    info.push_back( std::string( imageName().size() + 1, ' ' ) + "mzmq://" + m_server + ":" +
                    std::to_string( m_port ) );

    return info;
}
