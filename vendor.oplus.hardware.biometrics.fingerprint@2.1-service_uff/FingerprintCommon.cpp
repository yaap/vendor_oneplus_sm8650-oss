/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintCommon.h"

#include <chrono>

namespace android {
namespace fingerprint {

FingerprintCommon::~FingerprintCommon() {
    cancelUireadyWait();
}

int FingerprintCommon::waitUiready(int timeoutMs, int64_t* postedAgeUs) {
    std::unique_lock<std::mutex> lock(mMutex);
    if (postedAgeUs != nullptr) {
        *postedAgeUs = 0;
    }
    auto postedAge = [this]() -> int64_t {
        return static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - mUireadyAt)
                        .count());
    };
    if (mUireadyPosted) {
        if (postedAgeUs != nullptr) {
            *postedAgeUs = postedAge();
        }
        mUireadyPosted = false;
        return 0;
    }
    if (!mCond.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                        [this] { return mUireadyPosted || mUireadyCancelled; })) {
        return -1;
    }
    if (mUireadyCancelled) {
        return -1;
    }
    if (postedAgeUs != nullptr) {
        *postedAgeUs = postedAge();
    }
    mUireadyPosted = false;
    return 0;
}

void FingerprintCommon::postUiready() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mUireadyAt = std::chrono::steady_clock::now();
        mUireadyPosted = true;
        mUireadyCancelled = false;
    }
    mCond.notify_all();
}

void FingerprintCommon::resetUiready() {
    std::lock_guard<std::mutex> lock(mMutex);
    mUireadyPosted = false;
    mUireadyCancelled = false;
}

void FingerprintCommon::clearUiready() {
    std::lock_guard<std::mutex> lock(mMutex);
    mUireadyPosted = false;
}

void FingerprintCommon::clearUireadyCancellation() {
    std::lock_guard<std::mutex> lock(mMutex);
    mUireadyCancelled = false;
}

void FingerprintCommon::cancelUiready() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mUireadyPosted = false;
        mUireadyCancelled = true;
    }
    mCond.notify_all();
}

void* FingerprintCommon::waitThreadEntry(void* arg) {
    auto* self = static_cast<FingerprintCommon*>(arg);
    self->mWaitResult = self->waitUiready(self->mWaitTimeoutMs);
    return nullptr;
}

void FingerprintCommon::beginUireadyWaitAsync(int timeoutMs) {
    if (mWaitRunning) {
        joinUireadyWait();
    }
    mWaitResult = -1;
    mWaitTimeoutMs = timeoutMs;
    // Exceptions are disabled in this module, so std::thread creation
    // failure cannot be caught; pthread_create reports it as a return
    // code and the caller falls back to a sequential wait.
    const int rc = pthread_create(&mWaitThread, nullptr, &FingerprintCommon::waitThreadEntry, this);
    mWaitRunning = (rc == 0);
}

int FingerprintCommon::joinUireadyWait() {
    if (mWaitRunning) {
        (void)pthread_join(mWaitThread, nullptr);
    }
    mWaitRunning = false;
    return mWaitResult;
}

void FingerprintCommon::cancelUireadyWait() {
    if (!mWaitRunning) {
        return;
    }
    cancelUiready();
    joinUireadyWait();
}

}  // namespace fingerprint
}  // namespace android
