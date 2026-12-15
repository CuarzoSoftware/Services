#ifndef CZ_SVWORKER_H
#define CZ_SVWORKER_H

#include <CZ/Core/CZObject.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace CZ
{
    /**
     * @brief Runs blocking work (e.g. network requests) off the main thread, like CZBusWorker without a bus.
     *
     * A job returns its completion, run on the main thread. Destroying the worker sets cancelled()
     * (long jobs should check it, see SVCalDAV::setCancelFlag()), waits for the running job and
     * drops the pending ones and their completions.
     */
    class SVWorker final : public CZObject
    {
    public:
        using Job = std::function<std::function<void()>()>;

        SVWorker() noexcept;
        ~SVWorker() noexcept;

        void run(Job job) noexcept;

        /// Being destroyed: jobs should stop.
        const std::atomic<bool> &cancelled() const noexcept { return m_quit; }

    private:
        void loop() noexcept;
        void dispatch() noexcept;

        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::deque<Job> m_jobs;
        std::vector<std::function<void()>> m_done;
        std::atomic<bool> m_quit { false };
        std::shared_ptr<CZEventSource> m_wake;
        std::thread m_thread;
    };
}

#endif // CZ_SVWORKER_H
