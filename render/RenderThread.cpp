#include "RenderThread.h"

#include "../common/ProfilerMarkers.h"

#include <exception>
#include <utility>

namespace demo {

RenderThread::~RenderThread()
{
  stop();
}

void RenderThread::start(const char* name)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if(m_started)
    return;
  m_stop = false;
  m_busy = false;
  m_completedJobs = 0;
  m_started = true;
  m_thread = std::thread([this]() { run(); });
  (void)name;
}

void RenderThread::stop()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_started)
      return;
    m_stop = true;
  }
  m_jobCv.notify_all();
  m_idleCv.notify_all();
  if(m_thread.joinable())
    m_thread.join();
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_started = false;
    m_busy = false;
    m_jobs.clear();
  }
}

void RenderThread::submit(std::function<void()> job)
{
  if(!job)
    return;
  std::unique_lock<std::mutex> lock(m_mutex);
  if(!m_started)
  {
    // No worker: run inline so callers never silently drop a frame.
    lock.unlock();
    job();
    return;
  }
  // One-frame pipeline: wait for the previous job to finish before queueing the
  // next one, which also bounds the caller's slot reuse.
  m_idleCv.wait(lock, [this]() { return (!m_busy && m_jobs.empty()) || m_stop; });
  if(m_error)
  {
    std::exception_ptr error = m_error;
    m_error = nullptr;
    lock.unlock();
    std::rethrow_exception(error);
  }
  if(m_stop)
  {
    lock.unlock();
    job();
    return;
  }
  m_busy = true;
  m_jobs.push_back(std::move(job));
  m_jobCv.notify_one();
}

void RenderThread::waitIdle()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  m_idleCv.wait(lock, [this]() { return !m_busy && m_jobs.empty(); });
  if(m_error)
  {
    std::exception_ptr error = m_error;
    m_error = nullptr;
    lock.unlock();
    std::rethrow_exception(error);
  }
}

bool RenderThread::running() const noexcept
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_started;
}

uint64_t RenderThread::completedJobs() const noexcept
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_completedJobs;
}

void RenderThread::run()
{
  VKDEMO_CPU_SCOPE("Render.Thread");
  for(;;)
  {
    std::function<void()> job;
    {
      std::unique_lock<std::mutex> lock(m_mutex);
      m_jobCv.wait(lock, [this]() { return m_stop || !m_jobs.empty(); });
      if(m_stop && m_jobs.empty())
        return;
      job = std::move(m_jobs.front());
      m_jobs.pop_front();
      m_busy = true;
    }

    try
    {
      job();
    }
    catch(...)
    {
      // A recording failure must not terminate the process from the worker; hand
      // it back to the game thread on its next waitIdle()/submit().
      std::lock_guard<std::mutex> lock(m_mutex);
      m_error = std::current_exception();
    }

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      ++m_completedJobs;
      m_busy = false;
      m_idleCv.notify_all();
    }
  }
}

} // namespace demo
