#include "core/JobQueue.hpp"

#include <exception>
#include <utility>

namespace fc {

JobQueue::JobQueue(Handler handler, UpdateCallback onUpdate)
    : handler_(std::move(handler)), onUpdate_(std::move(onUpdate))
{
}

JobQueue::~JobQueue()
{
    shutdown();
}

void JobQueue::start()
{
    std::lock_guard lifecycleLock(lifecycleMutex_);
    {
        std::lock_guard lock(mutex_);
        if (running_ || stopRequested_ || worker_.joinable()) {
            return; // idempotent; never restarts after shutdown
        }
        running_ = true;
    }
    worker_ = std::thread(&JobQueue::workerLoop, this);
}

void JobQueue::shutdown()
{
    std::lock_guard lifecycleLock(lifecycleMutex_);
    {
        std::lock_guard lock(mutex_);
        stopRequested_ = true;
        for (const auto& state : all_) {
            state->cancel.store(true);
        }
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
            // Called from the worker itself (e.g. via a callback):
            // joining would deadlock, so detach instead.
            worker_.detach();
        } else {
            worker_.join();
        }
    }
}

std::string JobQueue::enqueue(ConversionJob job)
{
    ConversionJob snapshotCopy;
    {
        std::lock_guard lock(mutex_);
        if (stopRequested_) {
            return ""; // dropped after shutdown (documented in header)
        }
        ++counter_;
        job.id = "job-" + std::to_string(counter_);
        job.status = JobStatus::Queued;
        auto state = std::make_shared<State>();
        state->job = job;
        snapshotCopy = state->job;
        queue_.push_back(state);
        all_.push_back(state);
    }
    cv_.notify_one();
    notifyUpdate(snapshotCopy); // after unlocking
    return snapshotCopy.id;
}

void JobQueue::cancel(const std::string& id)
{
    std::lock_guard lock(mutex_);
    for (const auto& state : all_) {
        if (state->job.id == id) {
            state->cancel.store(true); // flag only; worker/handler transitions status
            break;
        }
    }
}

void JobQueue::cancelAll()
{
    std::lock_guard lock(mutex_);
    for (const auto& state : all_) {
        state->cancel.store(true);
    }
}

std::vector<ConversionJob> JobQueue::snapshot() const
{
    std::lock_guard lock(mutex_);
    std::vector<ConversionJob> result;
    result.reserve(all_.size());
    for (const auto& state : all_) {
        result.push_back(state->job);
    }
    return result;
}

bool JobQueue::busy() const
{
    return currentBusy_.load();
}

void JobQueue::notifyUpdate(const ConversionJob& copy) const
{
    if (!onUpdate_) {
        return;
    }
    try {
        onUpdate_(copy);
    } catch (...) {
        // A throwing UI callback must not kill the worker thread.
    }
}

void JobQueue::mergeAndNotify(const std::shared_ptr<State>& state,
                              const ConversionJob& reported)
{
    ConversionJob copy;
    {
        std::lock_guard lock(mutex_);
        // Merge progress fields only; all other fields are stored
        // authoritatively when the handler returns (final store).
        state->job.status = reported.status;
        state->job.progress = reported.progress;
        state->job.errorMessage = reported.errorMessage;
        copy = state->job;
    }
    notifyUpdate(copy); // after unlocking
}

void JobQueue::workerLoop()
{
    // Progress sink handed to the handler via ConversionContext.
    struct SinkAdapter : IProgressSink {
        JobQueue* queue = nullptr;
        std::shared_ptr<State> state;
        void onProgress(const ConversionJob& job) override
        {
            queue->mergeAndNotify(state, job);
        }
    };

    while (true) {
        std::shared_ptr<State> state;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopRequested_ || !queue_.empty(); });
            if (queue_.empty()) {
                running_ = false; // stop requested and queue drained
                return;
            }
            state = queue_.front();
            queue_.pop_front();
        }

        currentBusy_.store(true);

        // The handler works on a worker-local copy, so snapshot() can
        // never race with handler mutations; the stored job is updated
        // under the mutex via the sink merge and the final store below.
        ConversionJob working;
        {
            std::lock_guard lock(mutex_);
            working = state->job;
        }

        if (state->cancel.load()) {
            // Cancelled before the handler ran (including shutdown drain).
            {
                std::lock_guard lock(mutex_);
                state->job.status = JobStatus::Cancelled;
                state->job.errorMessage = "Cancelled";
                working = state->job;
            }
            notifyUpdate(working);
            currentBusy_.store(false);
            continue;
        }

        SinkAdapter sink;
        sink.queue = this;
        sink.state = state;
        ConversionContext ctx;
        ctx.progress = &sink;
        ctx.cancelRequested = &state->cancel;

        ConvertResult result{false, ""};
        if (handler_) {
            try {
                result = handler_(working, ctx);
            } catch (const std::exception& e) {
                result = ConvertResult{false, e.what()};
            } catch (...) {
                result = ConvertResult{false, "Unknown exception"};
            }
        } else {
            result = ConvertResult{false, "No handler"};
        }

        // Final status reconciliation (worker-local copy only).
        if (working.status == JobStatus::Cancelled) {
            // Handler already transitioned to Cancelled; keep it.
            if (working.errorMessage.empty()) {
                working.errorMessage = "Cancelled";
            }
        } else if (state->cancel.load()) {
            if (!(result.ok && working.status == JobStatus::Succeeded)) {
                working.status = JobStatus::Cancelled;
                working.errorMessage = "Cancelled";
            }
        } else if (!result.ok) {
            if (working.status == JobStatus::Running ||
                working.status == JobStatus::Queued) {
                working.status = JobStatus::Failed;
                working.errorMessage = result.error;
            }
        } else if (working.status == JobStatus::Running ||
                   working.status == JobStatus::Queued) {
            // Handler reported success without setting a final status.
            working.status = JobStatus::Succeeded;
            working.progress = 1.0;
            working.errorMessage.clear();
        }

        ConversionJob finalCopy;
        {
            std::lock_guard lock(mutex_);
            state->job = working;
            finalCopy = state->job;
        }
        notifyUpdate(finalCopy); // after unlocking
        currentBusy_.store(false);
    }
}

} // namespace fc
