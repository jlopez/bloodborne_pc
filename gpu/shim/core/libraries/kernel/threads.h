// bbport: host threads that may call guest code (AvPlayer allocator callbacks).
// Each thread gets a guest TCB (GS base, TLS) from the C runtime before running.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include "common/types.h"
#include "core/libraries/kernel/threads/pthread.h"

extern "C" void runtime_thread_attach_host(const char* name);

namespace Libraries::Kernel {
class Thread {
public:
    Thread() = default;
    ~Thread() { Stop(); }
    void Run(std::function<void(std::stop_token)>&& func) {
        auto shared = std::make_shared<State>();
        state = shared;
        thread = std::jthread([func = std::move(func), shared](std::stop_token stop) {
            shared->id.store(std::this_thread::get_id());
            runtime_thread_attach_host("bb:hle");
            func(stop);
            shared->finished.store(true);
        });
    }
    // AvPlayer joins one Thread from two threads at once (Stop() on the caller's thread, and the
    // demuxer's end-of-stream path), and each decoder "joins" itself as it returns. A thread's
    // own Join is a no-op (whoever stops or destroys the object joins it); the others take turns,
    // so no pthread is joined twice or joined while it detaches itself (macOS: hangs in
    // _pthread_join; Windows: the join fails).
    // bbport: these are called from guest code, which a C++ exception cannot unwind: a failed
    // join is logged and the thread detached instead.
    void Join() {
        if (Self()) return;
        std::lock_guard lock(join_mutex);
        if (!thread.joinable()) return;
        try {
            thread.join();
        } catch (const std::system_error& error) {
            // Windows (libc++ on Win32 threads): the join can fail although the thread is fine.
            // Wait for its function to return, so nothing it uses is freed under it, then let go.
            std::fprintf(stderr, "HLE thread: join failed (%s); waiting for it to finish\n", error.what());
            for (int waited = 0; state && !state->finished.load() && waited < 5000; ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (thread.joinable()) thread.detach();
        }
    }
    bool Joinable() const { return thread.joinable(); }
    void Stop() {
        if (thread.joinable()) {
            thread.request_stop(); // before the turn: a joiner may be waiting for this thread to stop
            Join();
        }
    }

private:
    struct State {
        std::atomic<std::thread::id> id{};
        std::atomic<bool> finished{false};
    };
    bool Self() const { return state && state->id.load() == std::this_thread::get_id(); }
    std::jthread thread;
    std::shared_ptr<State> state;
    std::mutex join_mutex;
};
} // namespace Libraries::Kernel
