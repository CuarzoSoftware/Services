#include <CZ/Services/Private/SVWorker.h>
#include <CZ/Core/CZEventSource.h>
#include <sys/eventfd.h>

using namespace CZ;

SVWorker::SVWorker() noexcept
{
    const int fd { eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK) };

    if (fd < 0)
        return;

    m_wake = CZEventSource::Make(fd, EPOLLIN, CZOwn::Own, [this](int fd, UInt32, CZEventSource*) {
        eventfd_t v;
        eventfd_read(fd, &v);
        dispatch();
    });

    if (m_wake)
        m_thread = std::thread([this]{ loop(); });
}

SVWorker::~SVWorker() noexcept
{
    {
        std::lock_guard lock { m_mutex };
        m_quit = true;
        m_jobs.clear();
    }

    m_cv.notify_one();

    if (m_thread.joinable())
        m_thread.join();
}

void SVWorker::run(Job job) noexcept
{
    if (!m_thread.joinable())
    {
        if (auto done { job() })
            done();
        return;
    }

    {
        std::lock_guard lock { m_mutex };
        m_jobs.emplace_back(std::move(job));
    }

    m_cv.notify_one();
}

void SVWorker::loop() noexcept
{
    while (true)
    {
        Job job;

        {
            std::unique_lock lock { m_mutex };
            m_cv.wait(lock, [this]{ return m_quit || !m_jobs.empty(); });

            if (m_quit)
                return;

            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }

        auto done { job() };

        if (!done)
            continue;

        {
            std::lock_guard lock { m_mutex };

            if (m_quit)
                return;

            m_done.emplace_back(std::move(done));
        }

        eventfd_write(m_wake->fd(), 1);
    }
}

void SVWorker::dispatch() noexcept
{
    std::vector<std::function<void()>> done;

    {
        std::lock_guard lock { m_mutex };
        done.swap(m_done);
    }

    for (auto &f : done)
        f();
}
