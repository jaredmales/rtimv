/** \file rtimvJpegEncoder.cpp
 * \brief Encode immutable image snapshots and return results to the server owner thread.
 */

#include "rtimvJpegEncoder.hpp"
#include "rtimvServerThread.hpp"

#include <QBuffer>
#include <QMetaObject>
#include <QRunnable>

#include <algorithm>
#include <cassert>
#include <functional>
#include <utility>

namespace
{

/// Encode an immutable frame with an independent Qt buffer and writer.
class jpegEncodeTask : public QRunnable
{
  public:
    /// Take ownership of the frame and its completion callback.
    jpegEncodeTask( QImage image,                               /**< [in] Immutable frame snapshot. */
                    int quality,                                /**< [in] JPEG quality. */
                    std::function<void( std::string )> complete /**< [in] Callback posting the result to the owner. */
                    )
        : m_image( std::move( image ) ), m_quality( quality ), m_complete( std::move( complete ) )
    {
    }

    /// Encode the frame and post the payload, or post an empty result if encoding fails.
    void run() override
    {
        std::string jpeg;
        QByteArray bytes;
        QBuffer buffer( &bytes );
        if( buffer.open( QIODevice::WriteOnly ) && m_image.save( &buffer, "jpeg", m_quality ) )
        {
            jpeg.assign( bytes.constData(), static_cast<size_t>( bytes.size() ) );
        }
        m_image = QImage{};
        m_complete( std::move( jpeg ) );
    }

  private:
    QImage m_image; ///< Immutable snapshot held only until encoding finishes.

    int m_quality; ///< Quality captured with the snapshot.

    std::function<void( std::string )> m_complete; ///< Posts the payload without accessing session state.
};

} // namespace

rtimvJpegEncoder::~rtimvJpegEncoder()
{
    m_workers.waitForDone();
    for( auto *session : m_active )
    {
        session->finishImageEncode( {}, true );
        session->rpcEnd();
    }
}

void rtimvJpegEncoder::setWorkerCount( int count )
{
    assert( count > 0 && m_active.empty() && m_waiting.empty() );
    m_workers.setMaxThreadCount( count );
}

void rtimvJpegEncoder::enqueue( rtimvServerThread *session )
{
    assert( QThread::currentThread() == thread() && session->thread() == thread() );
    m_waiting.emplace_back( session );
    dispatch();
}

void rtimvJpegEncoder::encode( rtimvServerThread *session, QImage snapshot, int quality )
{
    assert( QThread::currentThread() == thread() );
    assert( m_active.size() < static_cast<size_t>( m_workers.maxThreadCount() ) );
    m_active.push_back( session );
    session->rpcBegin();

    m_workers.start( new jpegEncodeTask( std::move( snapshot ),
                                         quality,
                                         [this, session]( std::string jpeg )
                                         {
                                             QMetaObject::invokeMethod(
                                                 this,
                                                 [this, session, jpeg = std::move( jpeg )]() mutable
                                                 { complete( session, std::move( jpeg ) ); },
                                                 Qt::QueuedConnection );
                                         } ) );
}

void rtimvJpegEncoder::dispatch()
{
    while( !m_waiting.empty() && m_active.size() < static_cast<size_t>( m_workers.maxThreadCount() ) )
    {
        auto session = m_waiting.front();
        m_waiting.pop_front();
        if( session )
        {
            session->serviceImageRequest( true );
        }
    }
}

void rtimvJpegEncoder::complete( rtimvServerThread *session, std::string jpeg )
{
    assert( QThread::currentThread() == thread() );
    const auto active = std::find( m_active.begin(), m_active.end(), session );
    assert( active != m_active.end() );
    m_active.erase( active );
    session->finishImageEncode( std::move( jpeg ), false );
    session->rpcEnd();
    dispatch();
}
