#include "RenderThread.h"

#include "../common/ProfilerMarkers.h"

#include <exception>
#include <utility>
#include <stdexcept>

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
  if(m_error)
    std::rethrow_exception(std::exchange(m_error, nullptr));
  m_stop = false;
  m_busy = false;
  m_completedJobs = 0;
  m_thread = std::thread([this]() { run(); });
  m_workerId = m_thread.get_id();
  m_started = true;
  (void)name;
}

void RenderThread::stop()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_started)
      return;
    if(m_workerId == std::this_thread::get_id())
      throw std::logic_error("RenderThread cannot join itself");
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
    m_pending = {};
  }
}

void RenderThread::submit(std::function<void()> job)
{
  if(!job)
    return;
  std::unique_lock<std::mutex> lock(m_mutex);
  if(m_stop || (m_started && m_workerId == std::this_thread::get_id()))
    throw std::logic_error("RenderThread submission after stop or from its own worker");
  if(!m_started)
  {
    // No worker: run inline so callers never silently drop a frame.
    lock.unlock();
    job();
    return;
  }
  // One-frame pipeline: wait for the previous job to finish before queueing the
  // next one, which also bounds the caller's slot reuse.
  m_idleCv.wait(lock, [this]() { return (!m_busy && !m_pending) || m_stop; });
  if(m_error)
  {
    std::exception_ptr error = m_error;
    m_error = nullptr;
    lock.unlock();
    std::rethrow_exception(error);
  }
  if(m_stop)
    throw std::logic_error("RenderThread stopped while waiting for a frame slot");
  m_pending = std::move(job);
  m_busy = true;
  m_jobCv.notify_one();
}

void RenderThread::waitIdle()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  if(m_started && m_workerId == std::this_thread::get_id())
    throw std::logic_error("RenderThread cannot wait on itself");
  m_idleCv.wait(lock, [this]() { return !m_busy && !m_pending; });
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
      m_jobCv.wait(lock, [this]() { return m_stop || static_cast<bool>(m_pending); });
      if(m_stop && !m_pending)
        return;
      job = std::exchange(m_pending, {});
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

    job = {}; // Release frame owners before the producer may reuse the slot.
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      ++m_completedJobs;
      m_busy = false;
      m_idleCv.notify_all();
    }
  }
}

} // namespace demo
