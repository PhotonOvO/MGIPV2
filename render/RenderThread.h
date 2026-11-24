#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

namespace demo {

// Serial worker used to move frame recording off the game/main thread.
//
// The game thread hands a self-contained job (a RenderParams snapshot) to this
// thread and immediately continues with the next frame's app logic; the worker
// runs the job while the game thread prepares the next frame. The pipeline is
// one frame deep: submit() waits until the previous job has finished, which is
// what bounds reuse of the caller's frame slot.
//
// Ownership rules for the queued job:
//   - the job captures only pointers/data the game thread will not mutate until
//     the job has completed (see RenderThread::waitIdle), and
//   - the job must not touch game-thread-owned state such as ImGui.
class RenderThread
{
public:
  RenderThread() = default;
  ~RenderThread();

  RenderThread(const RenderThread&) = delete;
  RenderThread& operator=(const RenderThread&) = delete;

  void start(const char* name = "Render");
  // Drains queued jobs, then joins. Idempotent.
  void stop();

  // Enqueues `job`; blocks while `maxPending` jobs are already outstanding.
  void submit(std::function<void()> job);

  // Blocks until every queued job has finished and the worker is idle.
  void waitIdle();

  [[nodiscard]] bool running() const noexcept;
  [[nodiscard]] uint64_t completedJobs() const noexcept;

private:
  void run();

  mutable std::mutex m_mutex;
  std::condition_variable m_jobCv;
  std::condition_variable m_idleCv;
  std::deque<std::function<void()>> m_jobs;
  std::thread m_thread;
  uint64_t m_completedJobs{0};
  bool m_busy{false};
  std::exception_ptr m_error;
  bool m_stop{false};
  bool m_started{false};
};

} // namespace demo
