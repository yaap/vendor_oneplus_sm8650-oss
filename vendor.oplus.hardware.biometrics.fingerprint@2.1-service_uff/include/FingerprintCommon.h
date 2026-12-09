/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <pthread.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace android {
namespace fingerprint {

// UI-ready handshake shared by the core and the optical path.
class FingerprintCommon {
  public:
    FingerprintCommon() = default;
    ~FingerprintCommon();

    // Blocks until the UI-ready event arrives or the timeout (ms) elapses.
    // When postedAgeUs is non-null it receives how long the event had already
    // been posted before this call; zero when it arrives while waiting.
    int waitUiready(int timeoutMs = 500, int64_t* postedAgeUs = nullptr);

    // Signals the UI-ready wait.
    void postUiready();

    // Drops a UI-ready post left behind by the previous operation. A new touch
    // must wait for the overlay belonging to that touch, not consume an event
    // that arrived while the display was off or waking.
    void resetUiready();

    // Drops a posted UI-ready event without clearing a pending cancellation.
    // Used when the panel reports that the overlay/HBM has gone away.
    void clearUiready();

    // Clears a cancellation left by the previous operation without dropping a
    // UI_READY that may already have been posted for the new one.
    void clearUireadyCancellation();

    // Wakes a pending waitUiready and makes it fail. Used when an operation is
    // cancelled or the HAL is shutting down, so a capture waiting for the UI
    // does not keep the worker busy.
    void cancelUiready();

    // Asynchronous waitUiready for the touch worker: runs the wait on a
    // helper thread so pre-capture TA work can overlap the panel handshake.
    // Worker-thread only (begin/join/cancel are called from the one worker);
    // every begin must be matched by joinUireadyWait() or
    // cancelUireadyWait() before the next begin or destruction. Thread
    // creation failure leaves uireadyWaitRunning() false and the caller
    // falls back to a sequential waitUiready().
    void beginUireadyWaitAsync(int timeoutMs);
    bool uireadyWaitRunning() const { return mWaitRunning; }
    int joinUireadyWait();
    void cancelUireadyWait();

  private:
    static void* waitThreadEntry(void* arg);

    std::mutex mMutex;
    std::condition_variable mCond;
    std::chrono::steady_clock::time_point mUireadyAt;
    bool mUireadyPosted = false;
    bool mUireadyCancelled = false;

    // Worker-thread-only async wait state (see beginUireadyWaitAsync). A
    // raw pthread_t, not std::thread: this module builds with exceptions
    // disabled, so thread creation failure must come back as a return code
    // from pthread_create(), not as a thrown std::system_error.
    pthread_t mWaitThread = {};
    int mWaitTimeoutMs = 0;
    int mWaitResult = -1;
    bool mWaitRunning = false;
};

}  // namespace fingerprint
}  // namespace android
