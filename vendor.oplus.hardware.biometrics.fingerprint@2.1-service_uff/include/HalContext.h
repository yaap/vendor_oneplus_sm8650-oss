/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintDriverAbi.h"
#include "FpTypes.h"
#include "PerfTrace.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace android {
namespace fingerprint {

class Device;
class FpCa;
class FingerprintCommon;
class FingerprintConfig;
class FingerprintNotify;
class IFingerprintCore;

// Process-wide owner of the fingerprint HAL subsystems.
class HalContext {
  public:
    HalContext();
    ~HalContext();

    HalContext(const HalContext&) = delete;
    HalContext& operator=(const HalContext&) = delete;

    // Brings up the CA, device and core. Returns 0 on success.
    int init();
    int deinit();

    // Waits until the touch worker is not running an operation. A new session
    // operation calls it before touching the TA so its setup cannot race an
    // operation that is still cleaning up.
    void waitForWorkIdle();

    // Blocks until the TA is ready after a transport failure. Returns false
    // when recovery is still running at the timeout. Session operations use it
    // so a touch that arrives during recovery is retried rather than losing
    // its enroll/authenticate session setup.
    bool waitForTaReady(int timeoutMs);

    // Requests an in-process TA restart after a transport failure. Single
    // flight: the first failing command schedules recovery, later failures
    // while recovery is active are ignored.
    void requestTaRecovery();

    // Hands a display touch to the operation worker. The driver reader and the
    // AIDL pointer path both come through here.
    void postTouchDown(PerfTrace::Source source);

    // Screen-on authentication may consume the UI_READY that was posted when
    // its overlay and HBM were configured before the touch. A screen-off or
    // display-wake operation must still drop that event and wait for the panel
    // after the touch. AOSP can start authentication while the display is
    // dozing; the later context update promotes reuse once the display is up.
    // UI_DISAPPEAR clears a latch left by an older overlay.
    void beginUireadyOperation(bool allowReuse, bool displayOn);
    void updateUireadyDisplayState(bool displayOn);
    void disableUireadyReuse();

    FpCa* ca() const { return mCa.get(); }
    Device* device() const { return mDevice.get(); }
    FingerprintCommon* common() const { return mCommon.get(); }
    FingerprintConfig* config() const { return mConfig.get(); }
    FingerprintNotify* notify() const { return mNotify.get(); }
    IFingerprintCore* core() const { return mCore.get(); }
    PerfTrace& perf() { return mPerf; }

    TaName selectedTa() const { return mTaName.load(std::memory_order_relaxed); }
    bool isInitialized() const { return mInitialized; }

  private:
    int selectAndStartTa();
    void onDeviceEvent(const driver::FingerprintMessage& message);

    // The driver reader hands touch-downs to this thread, so a capture that
    // waits for UI_READY cannot block the thread that delivers it. UI_READY and
    // touch-up stay on the reader (the vendor's EventThd/WorkThd split).
    void startWorkThread();
    void stopWorkThread();
    void workThreadLoop();

    // TA transport-failure recovery. The in-process restart closes and starts
    // the TA, restores its config, core state and active group, then lets
    // waiting session operations continue. If that fails the service exits so
    // init restarts the whole HAL.
    void startRecoveryThread();
    void stopRecoveryThread();
    void recoveryThreadLoop();
    bool recoverTa();

    std::unique_ptr<FpCa> mCa;
    std::unique_ptr<Device> mDevice;
    std::unique_ptr<FingerprintCommon> mCommon;
    std::unique_ptr<FingerprintConfig> mConfig;
    std::unique_ptr<FingerprintNotify> mNotify;
    std::unique_ptr<IFingerprintCore> mCore;
    PerfTrace mPerf;

    // Written by the session thread and read by the driver reader. Allowed is
    // true for an authentication operation; reuse is the current display gate.
    std::atomic<bool> mUireadyReuseAllowed{false};
    std::atomic<bool> mReuseUiready{false};

    // Written by the init/recovery thread, read by dump() on binder threads.
    std::atomic<TaName> mTaName{TaName::UffGx};
    // True once a TA variant loaded successfully; recovery then tries that
    // variant first instead of re-probing the ones before it.
    bool mTaSelected = false;
    bool mInitialized = false;

    std::thread mWorkThread;
    std::mutex mWorkMutex;
    std::condition_variable mWorkCond;
    std::condition_variable mWorkDoneCond;
    bool mWorkRunning = false;
    bool mTouchPending = false;
    bool mWorkActive = false;

    std::thread mRecoveryThread;
    std::mutex mRecoveryMutex;
    std::condition_variable mRecoveryCond;
    bool mRecoveryRunning = false;
    bool mRecoveryRequested = false;
    bool mTaReady = true;
};

}  // namespace fingerprint
}  // namespace android
