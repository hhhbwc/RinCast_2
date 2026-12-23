// FIFO background task queue used to move session teardown off the network threads.
// The receive/discovery loops only Post() work; a wedged old session can then never
// block Hello handling or discovery. Stop() drains queued tasks and joins the worker.
//
// RetirePool below is the second half (R32): teardown work that may block for seconds joining a
// stream thread must not sit in this FIFO either, because the next session's Start is queued
// behind it. A RetirePool task runs on its own detached thread and owns a strong reference to
// whatever it destroys, so that task is provably the last holder and never frees an object another
// thread is still using.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace rcs {

class TeardownQueue {
   public:
    TeardownQueue() = default;
    // Stop() joins the worker, so this is only ever reached from a thread that is not it: a queue
    // destroyed by one of its own tasks would leave a joinable handle here, and that is
    // std::terminate rather than a silent free-while-running. StreamServer (the only owner) is a
    // static of App, destroyed after Stop() from the shutdown path.
    ~TeardownQueue() { Stop(); }
    TeardownQueue(const TeardownQueue&) = delete;
    TeardownQueue& operator=(const TeardownQueue&) = delete;

    // Starts the worker. m_stopMutex serializes the thread-handle handover against Stop(), which
    // the old code did not: two racing Start() calls could overwrite a joinable std::thread and
    // terminate the process (R32 P1-5, same shape as report §8.2 for double Stop).
    void Start() {
        std::lock_guard handover(m_stopMutex);
        std::lock_guard lock(m_mutex);
        if (m_running) return;
        if (m_thread.joinable()) {
            if (m_thread.get_id() == std::this_thread::get_id()) {
                // A task restarted the queue from inside its own worker: the running loop is this
                // very thread, so there is no handle to take over and no new loop can start under it.
                // Refuse instead of overwriting a joinable thread, which is std::terminate.
                m_errors.fetch_add(1);
                return;
            }
            // A previous worker was stopped from one of its own tasks (Stop on the queue thread),
            // which leaves the handle behind: that loop already latched its own generation, so it is
            // on its way out, and releasing it here is safe - Start can offer a fresh loop instead of
            // refusing forever.
            m_thread.detach();
            m_thread = std::thread();
        }
        m_running = true;
        // No "stopped = false" here on purpose: the latch is per generation (see Loop), so an
        // abandoned worker of an older generation can never be talked back to sleep by this Start.
        m_generation = m_generation + 1;
        m_thread = std::thread([this, gen = m_generation] { Loop(gen); });
    }

    // Enqueues a task for FIFO execution. When the queue is not running the task runs
    // inline, so a teardown is never dropped.
    //
    // The inline path breaks the FIFO promise on purpose: the alternative is dropping the teardown.
    // It runs on whoever called Post - the receive thread included - so a caller must not rely on
    // "never blocks" while the queue is stopped, only on "never lost". Today that is unreachable in
    // the one place it would hurt: StreamServer::Stop clears m_running and joins the receive and
    // discovery loops before it stops the queue, and App starts and stops the server from its own
    // thread, so Post is only inline for the async UI path (DisconnectActive), where blocking is
    // exactly what that thread is there for. Task bodies keep the blocking part inside the retire
    // pool, which bounds what an inline run can cost.
    void Post(std::function<void()> task) {
        if (!task) return;
        {
            std::lock_guard lock(m_mutex);
            if (m_running) {
                m_queue.push_back(std::move(task));
                m_cv.notify_one();
                return;
            }
        }
        task();
    }

    // Drains every queued task, then joins the worker. Safe to call repeatedly.
    // Called from a task of this very queue it cannot join (deadlock) and the object must not die
    // underneath the loop, so it only latches the stop for this generation: the worker finishes the
    // queue, exits, and its handle is joined by the next off-thread Stop or released by the next Start.
    // (Detaching the current thread would end the wait but not the hazard: the loop still runs while
    // this object is being destroyed, which is the case Stop() must not make worse.)
    void Stop() {
        std::thread worker;
        bool selfStop = false;
        {
            std::lock_guard handover(m_stopMutex);
            std::lock_guard lock(m_mutex);
            m_running = false;
            // Generation-scoped instead of a flag: a Stop and a Start may overlap (the join below is
            // deliberately outside m_stopMutex, so it cannot hold the handover lock), and a shared
            // "stopped" bool that the next Start clears can put this worker back to sleep with its
            // handle being joined - the unbounded wait R32 P1-4 is about. (R32 P1-4)
            m_stopGeneration = m_generation;
            if (m_thread.joinable()) {
                if (m_thread.get_id() == std::this_thread::get_id())
                    selfStop = true;
                else
                    worker = std::move(m_thread);
            }
        }
        m_cv.notify_all();
        if (worker.joinable()) worker.join();
        if (selfStop) m_selfStopped.store(true);
    }

    bool Running() const {
        std::lock_guard lock(m_mutex);
        return m_running;
    }

    // Tasks still waiting for the worker (0 once a drain finished): what a bounded shutdown wait
    // checks before it declares the teardown converged.
    size_t Pending() const {
        std::lock_guard lock(m_mutex);
        return m_queue.size();
    }

    // True when a task stopped the queue from its own worker, so the caller knows the drain it
    // asked for may still be in progress on a thread it must not join.
    bool SelfStopped() const { return m_selfStopped.load(); }

   private:
    // True once this loop's generation was stopped. Never reset by Start, which is what lets an
    // abandoned worker leave even while a newer generation is already running.
    bool Stopped(uint64_t gen) const { return m_stopGeneration >= gen; }

    // `gen` is the Start() generation: a loop from an older generation leaves the queue alone at
    // once, so an abandoned worker can never run a task against a queue that moved on.
    void Loop(uint64_t gen) {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this, gen] { return Stopped(gen) || !m_queue.empty(); });
                if (gen != m_generation) return;
                if (m_queue.empty()) {
                    if (Stopped(gen)) return;
                    continue;
                }
                task = std::move(m_queue.front());
                m_queue.pop_front();
            }
            try {
                task();
            } catch (...) {
                // Tasks wrap their own logging; keep the worker alive regardless.
                m_errors.fetch_add(1);
            }
        }
    }

    mutable std::mutex m_mutex;
    std::mutex m_stopMutex;  // handover only, never taken by Loop: no lock cycle with m_mutex
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_queue;
    std::thread m_thread;
    uint64_t m_generation = 0;
    uint64_t m_stopGeneration = 0;  // every loop of generation <= this one must leave
    bool m_running = false;

   public:
    unsigned Errors() const { return m_errors.load(); }

   private:
    std::atomic<unsigned> m_errors{0};
    std::atomic<bool> m_selfStopped{false};
};

// A task queue with no ordering promise: every task gets its own detached thread, so a teardown
// that blocks (a stream destructor joining its capture/encode loop) can never hold up the next
// session's start in the FIFO. Tasks are counted, which lets a shutdown wait for them with a bound
// before it closes the socket they transmit on (R32 P0-4).
//
// How long that wait is, in one place. The bound is the measured worst case of what runs here: a
// quieted desktop stream's worker leaves within 150-300 ms and a device-loss rebuild path takes up
// to about 4 s (REVIEW_R32_BUG3_DESKTOP_20261222 section 4), while the VR and audio threads wake on
// their stop flags at once. 5 s sits above all of them. A task still running past it holds its own
// references, which is exactly why the caller is then allowed to close what it transmits on.
inline constexpr int kRetireWaitMs = 5000;

// Deliberately immortal: it is a leaked process-wide singleton, because a detached task must never
// be able to touch a pool that was destroyed underneath it. Nothing owns it, so nothing can die
// with work still running.
class RetirePool {
   public:
    // Post() returns false when no thread could be created; the caller then cleans up synchronously
    // instead of silently dropping the object it handed over.
    bool Post(std::function<void()> task) {
        if (!task) return true;
        {
            std::lock_guard lock(m_mutex);
            ++m_live;
        }
        try {
            // The callable owns every reference the task captured, and the closure that holds it is
            // destroyed by the thread machinery only AFTER this body returns. Moved into a local
            // here, it dies with the body's scope instead - and because `done` is constructed first,
            // it is destroyed LAST: the retired object's destructor has already run by the time
            // Finish() lets WaitIdle() return. Left in the closure, the count dropped while the last
            // reference was still alive, so a caller released from WaitIdle could free (or observe)
            // an object the task had not finished destroying yet.
            std::thread([this, fn = std::move(task)]() mutable {
                struct Done {
                    RetirePool* pool;
                    ~Done() { pool->Finish(); }
                } done{this};
                std::function<void()> task = std::move(fn);
                try {
                    task();
                } catch (...) {
                    m_errors.fetch_add(1);
                }
            }).detach();
            return true;
        } catch (const std::exception&) {
            Finish();
            return false;
        }
    }

    // True when nothing is running any more. timeoutMs is the hard bound the caller accepts:
    // a task that outlives it keeps its references (that is the whole point of the pool), so the
    // caller must not free anything the task can still reach.
    //
    // "Idle" means the retired object is already gone, not merely unreferenced by a running task:
    // Post() drops the callable (and every reference it captured) before it decrements the count,
    // so a caller released here may close what the task transmitted on without racing a destructor
    // that is still executing.
    bool WaitIdle(int timeoutMs) {
        std::unique_lock lock(m_mutex);
        return m_idleCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return m_live == 0; });
    }

    size_t Live() const {
        std::lock_guard lock(m_mutex);
        return m_live;
    }
    unsigned Errors() const { return m_errors.load(); }

    static RetirePool& Global() {
        // Leaked on purpose: see the immortal note above.
        static RetirePool* pool = new RetirePool();
        return *pool;
    }

   private:
    RetirePool() = default;
    void Finish() {
        {
            std::lock_guard lock(m_mutex);
            if (m_live) --m_live;
        }
        m_idleCv.notify_all();
    }

    mutable std::mutex m_mutex;
    std::condition_variable m_idleCv;
    size_t m_live = 0;
    std::atomic<unsigned> m_errors{0};
};

}  // namespace rcs
