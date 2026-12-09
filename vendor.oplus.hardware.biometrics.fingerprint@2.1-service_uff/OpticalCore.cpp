/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "OpticalCore.h"

#include "Device.h"
#include "FingerprintCommon.h"
#include "FingerprintNotify.h"
#include "HalContext.h"
#include "Utils.h"

#include <android-base/logging.h>

#include <array>
#include <chrono>
#include <thread>
#include <vector>

namespace android {
namespace fingerprint {

namespace {
constexpr int kAuthUireadyTimeoutMs = 1000;
constexpr int kEnrollUireadyTimeoutMs = 500;
constexpr int kMaxCaptureRetries = 3;
// AOSP commonly starts authentication one to two seconds before the finger
// arrives. Keep the pre-armed command for the operation, but send it again from
// the touch path after ten seconds so the TA is not left with stale state.
constexpr int64_t kAuthPrearmMaxAgeNs = 10'000'000'000;

uint64_t elapsedUs(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
}

bool taTransportLost(int ret) {
    return ret == kTaSendFailed || ret == kTaStaleCommand;
}

// Runs the UI-ready wait on a helper thread so pre-capture TA work (a fallback
// AuthenticateStart, or EnrollTemperature) overlaps the panel handshake
// instead of serializing ahead of it. The capture itself still runs only
// after both the TA work and the UI-ready wait complete, so the panel gate
// contract is unchanged. Falls back to a sequential wait when the thread
// cannot be created; the destructor cancels and joins as a safety net, and
// every caller joins explicitly before proceeding.
class UiWaitThread {
  public:
    UiWaitThread() = default;
    UiWaitThread(const UiWaitThread&) = delete;
    UiWaitThread& operator=(const UiWaitThread&) = delete;
    ~UiWaitThread() { cancelAndJoin(); }

    void start(FingerprintCommon* common, int timeoutMs) {
        mCommon = common;
        mStarted = false;
        mResult = -1;
        try {
            mThread = std::thread(
                    [this, timeoutMs] { mResult = mCommon->waitUiready(timeoutMs); });
            mStarted = true;
        } catch (...) {
            // Sequential wait is used instead; never let thread creation
            // failure escape into the worker loop.
            mStarted = false;
        }
    }

    bool running() const { return mStarted; }

    void cancelAndJoin() {
        if (!mStarted) {
            return;
        }
        if (mCommon != nullptr) {
            mCommon->cancelUiready();
        }
        join();
    }

    int join() {
        if (mStarted && mThread.joinable()) {
            mThread.join();
        }
        mStarted = false;
        return mResult;
    }

  private:
    FingerprintCommon* mCommon = nullptr;
    std::thread mThread;
    int mResult = -1;
    bool mStarted = false;
};
}  // namespace

OpticalCore::OpticalCore(HalContext* context) : IFingerprintCore(context) {}

int OpticalCore::init() {
    return IFingerprintCore::init();
}

void OpticalCore::refreshTemperature() {
    // The read itself is the shell temperature the driver exposes (thermal
    // zones, not tied to the panel mode); a failed read means the TA gets the
    // driver's "unknown" sentinel, as the vendor sends it.
    if (mContext->device()->lhbmTemperature(&mTemperature) != 0) {
        mTemperature = 1000;
        return;
    }
    if (mTemperature < -29 || mTemperature > 99) {
        mTemperature = 1000;
    }
}

int OpticalCore::abortEnroll(int ret) {
    // What the vendor's failure path does: tell the framework, end the enroll
    // session in the TA and abort the operation there. The finish is the half
    // that closes the session — without it the aborted enrollment stays open —
    // and the abort has to happen while the transport still works; otherwise
    // every later touch is rejected.
    reportError(isCancelled() ? FingerprintMsg::kErrorCanceled
                              : FingerprintMsg::kErrorUnableToProcess);
    // A transport failure means there is no live TA to finish or cancel. The
    // controller recovery path restarts it; sending more commands would only
    // produce another cascade of -14 errors. A stale command from before the
    // restart gets the same treatment.
    if (!taTransportLost(ret)) {
        enrollFinish();
        cancel();
    }
    return ret;
}

int OpticalCore::abortAuth(int ret) {
    // The vendor ends a failed authenticate with the TA-side finish, which is
    // what releases the operation there.
    reportError(isCancelled() ? FingerprintMsg::kErrorCanceled
                              : FingerprintMsg::kErrorUnableToProcess);
    // The TA is gone after a transport failure; recovery owns the restart.
    if (!taTransportLost(ret)) {
        authenticateFinish();
    }
    return ret;
}

int OpticalCore::enrollDown() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    mContext->device()->setGpioResetValue(1);
    mContext->perf().mark("enroll_enter");

    // Overlap the temperature work with the UI-ready wait: the vendor sends
    // EnrollTemperature before every enroll capture, and that round trip can
    // run while the panel turns HBM on. Capture still waits for both.
    FingerprintCommon* const common = mContext->common();
    UiWaitThread uiWait;
    if (common != nullptr) {
        uiWait.start(common, kEnrollUireadyTimeoutMs);
    }

    refreshTemperature();
    const int temperatureRet = setEnrollTemperature(mTemperature);
    if (temperatureRet != 0) {
        uiWait.cancelAndJoin();
        mContext->perf().mark("abort");
        return abortEnroll(temperatureRet);
    }
    mContext->perf().mark("enroll_down");

    if (common != nullptr) {
        const int uireadyRet =
                uiWait.running() ? uiWait.join() : common->waitUiready(kEnrollUireadyTimeoutMs);
        // A cancel wakes the wait so this worker can abort its TA state before
        // the cancellation signal acknowledges the framework. A timeout means
        // the touch was outside the sensor or lifted early; ignore it without
        // closing the enrollment session so the next touch can retry.
        if (isCancelled()) {
            mContext->perf().mark("abort");
            return abortEnroll(-1);
        }
        if (uireadyRet != 0) {
            mContext->perf().mark("ui_timeout");
            return 0;
        }
    }
    mContext->perf().mark("ui_wait");

    CaptureResult capture = {};
    int ret = captureImg(WorkMode::Enroll, 0, &capture);
    if (ret != 0) {
        mContext->perf().mark("abort");
        return abortEnroll(ret);
    }
    mContext->perf().mark("capture");

    int32_t feature = 0;
    const int featureRet = getFeature(WorkMode::Enroll, 0, &feature);
    if (featureRet != 0) {
        mContext->perf().mark("abort");
        return abortEnroll(featureRet);
    }
    mContext->perf().mark("feature");

    int32_t acquired = 0;
    uint32_t fid = 0;
    int32_t remaining = 0;
    ret = enrollImage(&acquired, &fid, &remaining);
    if (ret != 0) {
        mContext->perf().mark("abort");
        return abortEnroll(ret);
    }
    mContext->perf().mark("enroll_image");

    if (remaining <= 0) {
        // Last frame: persist the template first, the way the vendor does. A
        // failed save is fatal — telling the framework the enrollment finished
        // would leave it with a fingerprint the TA never stored.
        const int saveRet = enrollSaveTemplate();
        if (saveRet != 0) {
            LOG(ERROR) << "OpticalCore: cannot save the enroll template: " << saveRet;
            mContext->perf().mark("abort");
            return abortEnroll(saveRet);
        }
        mContext->perf().mark("save");
    }

    if (remaining <= 0) {
        // The vendor refreshes the enrollment list once the template is saved;
        // the TA answers with what it stored.
        std::vector<uint32_t> fingerIds;
        const int enumerateRet = enumerate(&fingerIds);
        if (enumerateRet != 0) {
            LOG(ERROR) << "OpticalCore: enumeration after enroll failed: " << enumerateRet;
        } else {
            LOG(INFO) << "OpticalCore: enrollments after save: " << fingerIds.size();
        }
    }
    mContext->perf().mark("enumerate");

    if (remaining <= 0) {
        // AIDL has no HIDL postEnroll() callback. Close the TA enrollment
        // session here, before the final progress callback, so the framework
        // cannot close the session and race a Cancel ahead of EnrollFinish.
        // Without this the next enrollment inherits remaining=0 from the
        // previous session and saves a template on its first touch.
        const int finishRet = enrollFinish();
        if (finishRet != 0) {
            LOG(WARNING) << "OpticalCore: cannot finish the enroll session: " << finishRet;
        }
    }
    mContext->perf().mark("finish");

    if (mNotify != nullptr) {
        mNotify->checkAcquiredInfo(acquired);
        mNotify->notifyEnrollResult(fid, mGroupId.load(), remaining);
    }
    mContext->perf().mark("notify");

    return 0;
}

int OpticalCore::prepareAuthenticate() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    // AOSP starts the authentication operation before the finger arrives. The
    // TA start command only carries the temperature and panel brightness, so
    // send it here and keep it off the touch path. A non-transport failure is
    // retried by authenticateDown() when the touch actually arrives (overlapped
    // with the UI-ready wait); a transport failure is reported to the
    // framework by the session layer and recovered by the controller.
    mAuthPrepared = false;
    const auto prearmStart = std::chrono::steady_clock::now();
    refreshTemperature();
    int32_t result = 0;
    const int ret = IFingerprintCore::authenticateStart(&result);
    if (ret == 0) {
        mAuthPreparedAtNs = static_cast<int64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
        mAuthPrepared = true;
    }
    mContext->perf().recordSetup("prearm", elapsedUs(prearmStart));
    return ret;
}

int OpticalCore::authenticateStart() {
    refreshTemperature();
    int32_t result = 0;
    return IFingerprintCore::authenticateStart(&result);
}

int OpticalCore::authenticateDown() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    mContext->device()->setGpioResetValue(1);
    mContext->perf().mark("auth_enter");

    bool prepared = mAuthPrepared.exchange(false);
    if (prepared) {
        const int64_t now = static_cast<int64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
        prepared = now - mAuthPreparedAtNs.load() <= kAuthPrearmMaxAgeNs;
    }

    // The common path is already pre-armed during authenticate(), so no TA
    // work remains before the UI wait. When the pre-arm did not run, failed,
    // or went stale, send AuthenticateStart concurrently with the UI-ready
    // wait on a helper thread instead of serializing it ahead of the panel
    // handshake. Capture below still runs only after both complete. The
    // fallback is kept as a safety net: a setup-time AuthenticateStart
    // failure retries here rather than failing a prompt the user has
    // already acknowledged with a touch.
    FingerprintCommon* const common = mContext->common();
    UiWaitThread uiWait;
    if (common != nullptr && !prepared) {
        uiWait.start(common, kAuthUireadyTimeoutMs);
    }
    const int startRet = prepared ? 0 : authenticateStart();
    if (startRet != 0) {
        uiWait.cancelAndJoin();
        mContext->perf().mark("abort");
        return abortAuth(startRet);
    }
    mContext->perf().mark("auth_start");

    if (common != nullptr) {
        const int uireadyRet =
                uiWait.running() ? uiWait.join() : common->waitUiready(kAuthUireadyTimeoutMs);
        // The same overlay handshake gates authentication. A failed wait must
        // not fall through to a capture. If the wait timed out, the touch was
        // outside the sensor area or lifted early; ignore it without aborting
        // the ongoing authentication session.
        if (isCancelled()) {
            mContext->perf().mark("abort");
            return abortAuth(-1);
        }
        if (uireadyRet != 0) {
            mContext->perf().mark("abort");
            return 0;
        }
    }
    mContext->perf().mark("ui_wait");

    int ret = 0;
    for (int attempt = 0; attempt < kMaxCaptureRetries; ++attempt) {
        CaptureResult capture = {};
        ret = captureImg(WorkMode::Authenticate, static_cast<uint32_t>(attempt), &capture);
        if (ret != 0) {
            break;
        }
        if (capture.resultType == static_cast<int32_t>(TaResult::NeedRetry) ||
            capture.resultType == static_cast<int32_t>(TaResult::NeedRetry2)) {
            continue;
        }
        break;
    }
    if (ret != 0) {
        mContext->perf().mark("abort");
        return abortAuth(ret);
    }
    mContext->perf().mark("capture");

    int32_t feature = 0;
    const int featureRet = getFeature(WorkMode::Authenticate, 0, &feature);
    if (featureRet != 0) {
        mContext->perf().mark("abort");
        return abortAuth(featureRet);
    }
    mContext->perf().mark("feature");

    int32_t fingerId = 0;
    int32_t result = 0;
    std::array<uint8_t, kHwAuthTokenSize> token = {};
    ret = authenticateCompare(0, &fingerId, &result, &token);
    if (ret != 0) {
        reportError(isCancelled() ? FingerprintMsg::kErrorCanceled
                                  : FingerprintMsg::kErrorUnableToProcess);
    }
    mContext->perf().mark("compare");

    // The token is complete after the compare. Publish it before the TA-side
    // finish so the framework can unlock while the cleanup still runs. The
    // worker stays busy until AuthenticateFinish returns, and the next
    // operation waits for it, so the TA still sees one operation at a time.
    if (mNotify != nullptr) {
        if (fingerId > 0) {
            mNotify->notifyAuthResult(static_cast<uint32_t>(fingerId), mGroupId.load(), token);
        } else {
            mNotify->checkAcquiredInfo(result);
            mNotify->notifyAuthResult(0, mGroupId.load(), token);
        }
    }
    mContext->perf().mark("result");

    if (!taTransportLost(ret)) {
        authenticateFinish();
    }
    mContext->perf().mark("finish");

    return ret;
}

IFingerprintCore* createFingerprintCore(HalContext* context) {
    return new OpticalCore(context);
}

}  // namespace fingerprint
}  // namespace android
