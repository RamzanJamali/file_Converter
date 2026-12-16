#pragma once

// wx-free sequential job queue: a single worker thread drains a FIFO
// of ConversionJobs, invoking the Handler for each one in enqueue
// order. Progress reported by the handler (via ConversionContext) is
// merged into the stored job copy and forwarded to the UpdateCallback;
// the callback is NEVER invoked while the internal mutex is held, so
// it may safely call snapshot()/busy()/cancel() re-entrantly.
//
// Lifecycle:
//  - start() is idempotent and spawns the worker thread. Jobs may be
//    enqueued before start(); they run once the worker is started.
//  - shutdown() is idempotent: it flags every known job cancelled,
//    wakes the worker, and joins it. A job currently being handled
//    stops cooperatively (the handler observes ConversionContext::
//    isCancelled()); jobs still queued are marked Cancelled without
//    invoking the handler.
//  - enqueue() after shutdown() is DROPPED: nothing is queued, no
//    callback is fired, and an empty string is returned. start()
//    after shutdown() is likewise a no-op (the queue never restarts).
//  - The destructor calls shutdown().
//  - cancel(id) / cancelAll() only set the per-job atomic cancel flag
//    (they never touch job fields from another thread); the worker /
//    handler transitions the job to Cancelled cooperatively.

#include "core/IConverter.hpp"
#include "core/Job.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fc {

class JobQueue {
public:
    using Handler = std::function<ConvertResult(ConversionJob&, const ConversionContext&)>;
    using UpdateCallback = std::function<void(const ConversionJob&)>;

    JobQueue(Handler handler, UpdateCallback onUpdate);
    ~JobQueue();

    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    void start();     // idempotent, spawns worker
    void shutdown();  // idempotent: cancelAll + join; see header note

    // Assigns id "job-N" (monotonic counter), forces status Queued,
    // queues the job, and notifies onUpdate with a snapshot copy
    // (after unlocking). Thread-safe. Returns the assigned id, or an
    // empty string if the queue is shut down (job dropped).
    std::string enqueue(ConversionJob job);

    void cancel(const std::string& id);
    void cancelAll();

    std::vector<ConversionJob> snapshot() const; // thread-safe copy in enqueue order
    bool busy() const; // worker processing a job

private:
    struct State {
        ConversionJob job;
        std::atomic<bool> cancel{false};
    };

    void workerLoop();
    void notifyUpdate(const ConversionJob& copy) const;
    void mergeAndNotify(const std::shared_ptr<State>& state, const ConversionJob& reported);

    Handler handler_;
    UpdateCallback onUpdate_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<State>> queue_;   // FIFO of pending jobs
    std::vector<std::shared_ptr<State>> all_;    // every accepted job, enqueue order
    std::thread worker_;
    std::mutex lifecycleMutex_;                  // serializes start()/shutdown() joins
    bool running_ = false;                       // guarded by mutex_
    bool stopRequested_ = false;                 // guarded by mutex_
    std::atomic<bool> currentBusy_{false};
    std::uint64_t counter_ = 0;                  // guarded by mutex_
};

} // namespace fc
