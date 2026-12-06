/** \file rtimvJpegEncoder.hpp
 * \brief Schedule asynchronous JPEG encoding across server image sessions.
 */

#ifndef rtimvJpegEncoder_hpp
#define rtimvJpegEncoder_hpp

#include <QImage>
#include <QPointer>
#include <QThreadPool>

#include <deque>
#include <string>
#include <vector>

class rtimvServerThread;

/// Admit image requests on the owner thread and encode their snapshots on a shared worker pool.
class rtimvJpegEncoder : public QObject
{
  public:
    /// Drain the workers and release active requests without processing queued completions.
    ~rtimvJpegEncoder() override;

    /// Set the worker limit before accepting requests.
    void setWorkerCount( int count /**< [in] Maximum concurrent JPEG encodes. */ );

    /// Add a session waiting for capacity. Each session may register once at a time.
    void enqueue( rtimvServerThread *session /**< [in] Owner-thread session awaiting a worker. */ );

    /// Start a JPEG job for a session that was granted capacity.
    void encode( rtimvServerThread *session, /**< [in] Session to complete on the owner thread. */
                 QImage snapshot,            /**< [in] Immutable image backing the reply. */
                 int quality                 /**< [in] Captured JPEG quality. */
    );

  private:
    /// Offer free capacity to waiting sessions in queue order.
    void dispatch();

    /// Deliver the result and offer capacity to another session.
    void complete( rtimvServerThread *session, /**< [in] Session held active by the job. */
                   std::string jpeg            /**< [in] Encoded bytes or an empty result on failure. */
    );

    /// Dedicated workers for server JPEG encoding.
    QThreadPool m_workers;

    /// Sessions awaiting capacity, without holding pending frame snapshots.
    std::deque<QPointer<rtimvServerThread>> m_waiting;

    /// Active sessions pinned through owner-thread completion or shutdown.
    std::vector<rtimvServerThread *> m_active;
};

#endif // rtimvJpegEncoder_hpp
