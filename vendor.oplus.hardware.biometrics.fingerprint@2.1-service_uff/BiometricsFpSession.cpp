/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "BiometricsFpSession.h"

#include "CancellationSignal.h"
#include "Device.h"
#include "FingerprintCommon.h"
#include "HalContext.h"
#include "IFingerprintCore.h"
#include "PerfTrace.h"

#include <aidl/android/hardware/biometrics/common/DisplayState.h>

#include <android-base/logging.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>

using aidl::android::hardware::biometrics::common::DisplayState;
using aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;
using aidl::android::hardware::biometrics::fingerprint::Error;
using aidl::android::hardware::keymaster::HardwareAuthToken;
using aidl::android::hardware::keymaster::HardwareAuthenticatorType;

namespace android {
namespace fingerprint {

namespace {
// Per-user directory the TA keeps the fingerprint data in. The framework keeps
// one active session per sensor, so a session binds this once when created.
constexpr char kUserDataPathFormat[] = "/data/vendor_de/%d/fpdata";
// A transport failure briefly takes the TA offline while the controller
// restarts it. Wait for that recovery rather than failing the operation setup.
constexpr int kTaReadyTimeoutMs = 2000;
// Reconciliation callbacks must not report a partial list just because the TA
// is still recovering: the framework treats what they return as the real
// enrollment set, so wait longer before falling back to an empty answer.
constexpr int kTaReconcileTimeoutMs = 5000;

// The display driver exposes the panel's fingerprint type in this node. Bit 4
// selects the local-HBM UI_READY timing: local-HBM panels post UI_READY when
// the prompt overlay is configured, while global-HBM panels post it when the
// pressed icon and whole-panel HBM turn on at touch time.
constexpr char kFpTypePath[] = "/sys/kernel/oplus_display/fp_type";
constexpr unsigned int kLocalHbmBit = 1u << 4;

bool panelUsesLocalHbm() {
    static const bool localHbm = [] {
        std::ifstream file(kFpTypePath);
        unsigned int fpType = 0;
        if (!(file >> fpType)) {
            LOG(WARNING) << "cannot read " << kFpTypePath
                         << "; assuming global HBM timing";
            return false;
        }
        const bool local = (fpType & kLocalHbmBit) != 0;
        LOG(INFO) << "fingerprint: panel fp_type=" << fpType
                  << " (" << (local ? "local" : "global") << " HBM)";
        return local;
    }();
    return localHbm;
}

// UI_READY reuse is only safe when the panel's HBM was already configured for
// this operation. Local-HBM panels do that when the prompt overlay appears.
// Global-HBM panels enable HBM with the fingerpress layer at touch time, so a
// latch present before the touch is stale and would start the capture before
// the panel is bright.
bool shouldReuseUiready(DisplayState state) {
    switch (state) {
        case DisplayState::LOCKSCREEN:
        case DisplayState::SCREENSAVER:
            return true;
        case DisplayState::UNKNOWN:
            return panelUsesLocalHbm();
        case DisplayState::NO_UI:
        case DisplayState::AOD:
            return false;
    }
    return false;
}

// The TA takes the auth token in its own serialized form rather than the AIDL
// one: a leading zero byte, the identifiers raw, the authenticator type and
// timestamp byte swapped and the MAC last. Reproduced from the vendor session,
// which builds the same buffer before sending its enroll command.
std::array<uint8_t, kHwAuthTokenSize> toTaAuthToken(const HardwareAuthToken& hat) {
    std::array<uint8_t, kHwAuthTokenSize> token = {};
    // token[0x00] stays zero and the MAC tail is zero-padded if short.
    memcpy(token.data() + 0x01, &hat.challenge, sizeof(hat.challenge));
    memcpy(token.data() + 0x09, &hat.userId, sizeof(hat.userId));
    memcpy(token.data() + 0x11, &hat.authenticatorId, sizeof(hat.authenticatorId));
    const uint32_t authenticatorType =
            __builtin_bswap32(static_cast<uint32_t>(hat.authenticatorType));
    memcpy(token.data() + 0x19, &authenticatorType, sizeof(authenticatorType));
    const uint64_t timestamp =
            __builtin_bswap64(static_cast<uint64_t>(hat.timestamp.milliSeconds));
    memcpy(token.data() + 0x1d, &timestamp, sizeof(timestamp));
    const size_t macLength = std::min<size_t>(hat.mac.size(), token.size() - 0x25);
    memcpy(token.data() + 0x25, hat.mac.data(), macLength);
    return token;
}

// The auth result carries the packed hw_auth_token_t the TA generated. A
// fingerprint token (type 2) is already host ordered; other types are byte
// swapped, which is what the vendor session applies.
HardwareAuthToken fromTaAuthToken(const std::array<uint8_t, kHwAuthTokenSize>& raw) {
    HardwareAuthToken hat = {};
    memcpy(&hat.challenge, raw.data() + 0x01, sizeof(hat.challenge));
    memcpy(&hat.userId, raw.data() + 0x09, sizeof(hat.userId));
    memcpy(&hat.authenticatorId, raw.data() + 0x11, sizeof(hat.authenticatorId));
    uint32_t authenticatorType = 0;
    memcpy(&authenticatorType, raw.data() + 0x19, sizeof(authenticatorType));
    uint64_t timestamp = 0;
    memcpy(&timestamp, raw.data() + 0x1d, sizeof(timestamp));
    if (authenticatorType !=
        static_cast<uint32_t>(HardwareAuthenticatorType::FINGERPRINT)) {
        authenticatorType = __builtin_bswap32(authenticatorType);
        timestamp = __builtin_bswap64(timestamp);
    }
    hat.authenticatorType = static_cast<HardwareAuthenticatorType>(authenticatorType);
    hat.timestamp.milliSeconds = static_cast<int64_t>(timestamp);
    hat.mac.assign(raw.data() + 0x25, raw.data() + 0x25 + 32);
    return hat;
}

void mapAcquired(int32_t code, AcquiredInfo* info, int32_t* vendorCode) {
    switch (code) {
        case 1:
            *info = AcquiredInfo::GOOD;
            break;
        case 3:
            *info = AcquiredInfo::SENSOR_DIRTY;
            break;
        case 5:
            *info = AcquiredInfo::TOO_FAST;
            break;
        case 0x67:
        case 0x3e9:
        case 0x3ea:
        case 0x457:
        case 0x458:
        case 0x459:
        case 0x45c:
        default:
            *info = AcquiredInfo::VENDOR;
            *vendorCode = code;
            break;
    }
}

uint64_t elapsedUs(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
}
}  // namespace

BiometricsFpSession::BiometricsFpSession(HalContext* context, int32_t sensorId, int32_t userId,
                                         std::shared_ptr<ISessionCallback> callback)
    : mContext(context), mSensorId(sensorId), mUserId(userId), mCallback(std::move(callback)) {}

BiometricsFpSession::~BiometricsFpSession() {
    close();
}

int BiometricsFpSession::init() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return -1;
    }
    if (mContext->notify() != nullptr) {
        mContext->notify()->setNotify([this](const FingerprintMsg& message) { notify(message); });
    }
    // One TA serves every user's session, so bind this session's store here,
    // at the point the vendor's createSession binds it. The framework keeps a
    // single active session per sensor and replaces it on a user switch, so no
    // later command has to rebind.
    if (bindGroup() != 0) {
        LOG(ERROR) << "BiometricsFpSession: cannot bind the database for user " << mUserId;
        if (mContext->notify() != nullptr) {
            mContext->notify()->setNotify(nullptr);
        }
        return -1;
    }
    return 0;
}

std::shared_ptr<BiometricsFpSession::ICancellationSignal>
BiometricsFpSession::makeCancellationSignal() {
    return ndk::SharedRefBase::make<CancellationSignal>([this]() {
        if (mContext == nullptr || mContext->core() == nullptr) {
            return;
        }
        // The framework cancels the operation's signal when it aborts the
        // operation — screen off, a higher-priority client, dismissal — and
        // never closes the session in between, so this is where the operation
        // ends. Stop accepting results from the operation, abort it in the TA,
        // wake the worker if it is waiting for UI_READY and release the touch
        // routing. Acknowledge immediately; the next operation waits for the
        // worker before it touches the TA, so cleanup does not delay the
        // framework's screen-off/wake handoff.
        mAcceptNotifications = false;
        mContext->core()->setWorkMode(WorkMode::Idle);
        mContext->core()->cancel();
        if (mContext->common() != nullptr) {
            mContext->common()->cancelUiready();
        }
        mContext->disableUireadyReuse();
        setTouchRouting(false);
        if (mCallback != nullptr) {
            mCallback->onError(Error::CANCELED, 0);
        }
    });
}

void BiometricsFpSession::notify(const FingerprintMsg& message) {
    if (mCallback == nullptr || !mAcceptNotifications.load()) {
        return;
    }
    switch (message.type) {
        case FingerprintMsg::kTypeAcquired: {
            AcquiredInfo info = AcquiredInfo::VENDOR;
            int32_t vendorCode = 0;
            mapAcquired(message.acquired, &info, &vendorCode);
            mCallback->onAcquired(info, vendorCode);
            break;
        }
        case FingerprintMsg::kTypeEnroll:
            mCallback->onEnrollmentProgress(static_cast<int32_t>(message.fid), message.remaining);
            break;
        case FingerprintMsg::kTypeRemoved:
            mCallback->onEnrollmentsRemoved({static_cast<int32_t>(message.fid)});
            break;
        case FingerprintMsg::kTypeAuthenticated: {
            const HardwareAuthToken hat = fromTaAuthToken(message.token);
            // Keystore matches this SID against the user-auth-bound key. A
            // zero value means the stored template never got the Gatekeeper
            // SID from the enrollment token, and the app's crypto operation
            // will fail even though the fingerprint matched.
            LOG(VERBOSE) << "BiometricsFpSession: auth token userId=" << hat.userId
                         << " authId=" << hat.authenticatorId;
            if (message.fid != 0) {
                mCallback->onAuthenticationSucceeded(static_cast<int32_t>(message.fid), hat);
            } else {
                mCallback->onAuthenticationFailed();
            }
            break;
        }
        case FingerprintMsg::kTypeInteractionDetected:
            mCallback->onInteractionDetected();
            break;
        case FingerprintMsg::kTypeError:
            // A capture interrupted by the framework's cancel reports CANCELED
            // here too, but the cancellation signal already acknowledged it.
            // Forwarding it would deliver the error twice, and a late copy
            // could land on the operation the acknowledgement unblocked.
            if (message.acquired != FingerprintMsg::kErrorCanceled) {
                mCallback->onError(static_cast<Error>(message.acquired), 0);
            }
            break;
        default:
            break;
    }
}

void BiometricsFpSession::dispatchTouch(bool down) {
    if (mIgnoreDisplayTouches || mContext == nullptr || mContext->core() == nullptr) {
        return;
    }
    if (down) {
        mContext->postTouchDown(PerfTrace::Source::Pointer);
    } else {
        mContext->core()->doTouchUpEvent();
    }
}

void BiometricsFpSession::setTouchRouting(bool enable) {
    if (mContext != nullptr && mContext->device() != nullptr) {
        mContext->device()->setTpEnabled(enable);
    }
}

int BiometricsFpSession::bindGroup() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return -1;
    }
    char path[48];
    snprintf(path, sizeof(path), kUserDataPathFormat, mUserId);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
            LOG(ERROR) << "BiometricsFpSession: TA not ready while binding group";
            return -1;
        }
        const int ret = mContext->core()->setActiveGroup(static_cast<uint32_t>(mUserId), path);
        // A transport failure means the command was discarded because the TA
        // is restarting; wait for it and bind again. Any other failure leaves
        // the session without its store, which is worse than failing it.
        if (ret != kTaSendFailed && ret != kTaStaleCommand) {
            return ret;
        }
    }
    LOG(ERROR) << "BiometricsFpSession: group bind keeps hitting TA recovery";
    return -1;
}

ndk::ScopedAStatus BiometricsFpSession::generateChallenge() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
        LOG(ERROR) << "BiometricsFpSession: TA not ready for challenge";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    // The framework puts this challenge into the Gatekeeper auth token that
    // enroll() receives. The TA compares it with the challenge it generated
    // here and stores the token's user id (the Gatekeeper SID) in the new
    // template; a HAL-made value makes the enrollment token invalid.
    uint64_t challenge = 0;
    const int ret = mContext->core()->preEnroll(&challenge);
    if (ret != 0) {
        LOG(ERROR) << "BiometricsFpSession: cannot start the enroll challenge: " << ret;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    std::lock_guard<std::mutex> lock(mMutex);
    mChallenge = static_cast<int64_t>(challenge);
    if (mCallback != nullptr) {
        mCallback->onChallengeGenerated(mChallenge);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::revokeChallenge(int64_t challenge) {
    bool revoked = false;
    if (mContext != nullptr && mContext->core() != nullptr) {
        if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
            LOG(ERROR) << "BiometricsFpSession: TA not ready to revoke the challenge";
        } else {
            // The framework revokes the challenge when the enrollment
            // finishes. The vendor sends PostEnroll here, which releases the
            // challenge and enrollment state in the TA.
            const int ret = mContext->core()->postEnroll();
            if (ret != 0) {
                LOG(WARNING) << "BiometricsFpSession: cannot revoke the enroll challenge: "
                             << ret;
            } else {
                revoked = true;
            }
        }
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mChallenge = 0;
    if (mCallback != nullptr) {
        // The vendor clears the reported challenge when PostEnroll fails.
        mCallback->onChallengeRevoked(revoked ? challenge : 0);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::enroll(const HardwareAuthToken& hat,
                                               std::shared_ptr<ICancellationSignal>* out) {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    IFingerprintCore* core = mContext->core();
    if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
        LOG(ERROR) << "BiometricsFpSession: TA not ready for enrollment";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    const auto setupStart = std::chrono::steady_clock::now();
    mContext->beginUireadyOperation(false, false);
    mContext->waitForWorkIdle();
    if (mContext->common() != nullptr) {
        mContext->common()->clearUireadyCancellation();
    }
    mContext->perf().clearSetup();
    // The challenge was generated and returned to the framework by
    // generateChallenge(); do not call PreEnroll again here or the TA will
    // compare the auth token against a different challenge.
    LOG(VERBOSE) << "BiometricsFpSession: enroll token userId=" << hat.userId
                 << " challenge=" << hat.challenge;
    const int enrollRet =
            core->enroll(toTaAuthToken(hat), static_cast<uint32_t>(mUserId));
    if (enrollRet != 0) {
        LOG(ERROR) << "BiometricsFpSession: cannot start enrollment: " << enrollRet;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mAcceptNotifications = true;
    core->setWorkMode(WorkMode::Enroll);
    setTouchRouting(true);
    mContext->perf().recordSetup("enroll", elapsedUs(setupStart));
    if (out != nullptr) {
        *out = makeCancellationSignal();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::authenticate(int64_t operationId,
                                                     std::shared_ptr<ICancellationSignal>* out) {
    return authenticateInternal(operationId, false, out);
}

ndk::ScopedAStatus BiometricsFpSession::authenticateInternal(
        int64_t operationId, bool reuseUiready,
        std::shared_ptr<ICancellationSignal>* out) {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    IFingerprintCore* core = mContext->core();
    if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
        LOG(ERROR) << "BiometricsFpSession: TA not ready for authentication";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    const auto setupStart = std::chrono::steady_clock::now();
    // Select the UI-ready mode before waiting for the previous worker, so this
    // operation's UI_READY is not dropped while the old AuthenticateFinish is
    // still unwinding.
    mContext->beginUireadyOperation(true, reuseUiready);
    mContext->waitForWorkIdle();
    if (mContext->common() != nullptr) {
        mContext->common()->clearUireadyCancellation();
    }
    mContext->perf().clearSetup();
    const int authRet =
            core->authenticate(static_cast<uint64_t>(operationId),
                               static_cast<uint32_t>(mUserId));
    if (authRet != 0) {
        LOG(ERROR) << "BiometricsFpSession: cannot start authentication: " << authRet;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // AOSP has already started authentication when the finger arrives. Give
    // the TA its start command now, before accepting results or arming the
    // work mode, so a dead transport fails the setup cleanly instead of
    // leaving an armed operation waiting on a TA that is restarting. A
    // non-transport failure keeps the previous behavior: the touch path
    // retries AuthenticateStart, overlapped with the UI-ready wait.
    const int prepareRet = core->prepareAuthenticate();
    if (prepareRet == kTaSendFailed || prepareRet == kTaStaleCommand) {
        LOG(ERROR) << "BiometricsFpSession: TA failed while preparing authentication";
        mAcceptNotifications = false;
        core->setWorkMode(WorkMode::Idle);
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mAcceptNotifications = true;
    core->setWorkMode(WorkMode::Authenticate);
    setTouchRouting(true);
    mContext->perf().recordSetup("auth", elapsedUs(setupStart));
    if (out != nullptr) {
        *out = makeCancellationSignal();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::detectInteraction(
        std::shared_ptr<ICancellationSignal>* out) {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
        LOG(ERROR) << "BiometricsFpSession: TA not ready for interaction detect";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // No TA command here: the group was bound when the session was created and
    // The detect path arms the work mode, UI-ready, and touch routing.
    const auto setupStart = std::chrono::steady_clock::now();
    mContext->beginUireadyOperation(false, false);
    mContext->waitForWorkIdle();
    if (mContext->common() != nullptr) {
        mContext->common()->clearUireadyCancellation();
    }
    mContext->perf().clearSetup();
    mAcceptNotifications = true;
    mContext->core()->setWorkMode(WorkMode::Detect);
    setTouchRouting(true);
    mContext->perf().recordSetup("detect", elapsedUs(setupStart));
    if (out != nullptr) {
        *out = makeCancellationSignal();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::enumerateEnrollments() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::vector<uint32_t> fingerIds;
    if (!mContext->waitForTaReady(kTaReconcileTimeoutMs)) {
        // The framework does not catch service-specific errors from this
        // callback path; report the empty list and let recovery finish. The
        // next enumeration reconciles the real list.
        LOG(ERROR) << "BiometricsFpSession: TA not ready for enumeration";
    } else {
        mContext->waitForWorkIdle();
        const int ret = mContext->core()->enumerate(&fingerIds);
        if (ret != 0) {
            LOG(ERROR) << "BiometricsFpSession: enumeration failed: " << ret;
            fingerIds.clear();
        }
    }
    if (mCallback != nullptr) {
        std::vector<int32_t> ids;
        ids.reserve(fingerIds.size());
        for (uint32_t id : fingerIds) {
            ids.push_back(static_cast<int32_t>(id));
        }
        mCallback->onEnrollmentsEnumerated(ids);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::removeEnrollments(
        const std::vector<int32_t>& enrollmentIds) {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (!mContext->waitForTaReady(kTaReadyTimeoutMs)) {
        // Never surface a TA/recovery failure as an exception here: the
        // framework does not catch service-specific errors on this path and its
        // system server would restart. The next removal/enumeration retries.
        LOG(ERROR) << "BiometricsFpSession: TA not ready for removal";
        return ndk::ScopedAStatus::ok();
    }
    mContext->waitForWorkIdle();
    mAcceptNotifications = true;
    for (int32_t id : enrollmentIds) {
        // A failed removal must not surface as an exception while the TA itself
        // is healthy: the framework does not catch service-specific errors here
        // and its system server would restart. The core logs the TA's status.
        const int ret = mContext->core()->remove(static_cast<uint32_t>(mUserId),
                                                 static_cast<uint32_t>(id));
        if (ret == kTaSendFailed || ret == kTaStaleCommand) {
            LOG(ERROR) << "BiometricsFpSession: removal transport failed";
            break;
        }
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::getAuthenticatorId() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    uint64_t id = 0;
    if (!mContext->waitForTaReady(kTaReconcileTimeoutMs)) {
        // Keep this callback path exception-free for the same reason as
        // removal/enumeration: a recovery failure must not restart the system
        // server. The next query updates the id.
        LOG(ERROR) << "BiometricsFpSession: TA not ready for authenticator id";
    } else {
        mContext->waitForWorkIdle();
        const int ret = mContext->core()->getAuthenticatorId(&id);
        if (ret != 0) {
            LOG(ERROR) << "BiometricsFpSession: authenticator id query failed: " << ret;
        } else {
            mAuthenticatorId = static_cast<int64_t>(id);
        }
    }
    if (mCallback != nullptr) {
        mCallback->onAuthenticatorIdRetrieved(static_cast<int64_t>(id));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::invalidateAuthenticatorId() {
    if (mCallback != nullptr) {
        // The vendor reports the current id back; the framework records it for
        // Keystore, so a hardcoded zero would desynchronize its map.
        mCallback->onAuthenticatorIdInvalidated(mAuthenticatorId);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::resetLockout(const HardwareAuthToken& hat) {
    (void)hat;
    if (mCallback != nullptr) {
        mCallback->onLockoutCleared();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::close() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mClosed) {
        return ndk::ScopedAStatus::ok();
    }
    mClosed = true;
    mAcceptNotifications = false;
    if (mContext != nullptr && mContext->core() != nullptr) {
        // Drops the session's work mode, so touches arriving after it do
        // nothing, then aborts any operation still open in the TA. The vendor
        // posts the same cancel before it reports the session closed; without
        // it a user switch can leave the next session's first command in a
        // stale state.
        mContext->core()->setWorkMode(WorkMode::Idle);
        mContext->core()->cancel();
    }
    if (mContext != nullptr && mContext->common() != nullptr) {
        mContext->common()->cancelUiready();
    }
    if (mContext != nullptr) {
        mContext->disableUireadyReuse();
    }
    setTouchRouting(false);
    if (mContext != nullptr) {
        // Do not let the next session run while this one is still unwinding.
        mContext->waitForWorkIdle();
    }
    if (mContext != nullptr && mContext->notify() != nullptr) {
        // The worker has finished; detach it before the session closes.
        mContext->notify()->setNotify(nullptr);
    }
    if (mCallback != nullptr) {
        mCallback->onSessionClosed();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::onPointerDown(int32_t pointerId, int32_t x, int32_t y,
                                                      float minor, float major) {
    (void)pointerId;
    (void)x;
    (void)y;
    (void)minor;
    (void)major;
    dispatchTouch(true);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::onPointerUp(int32_t pointerId) {
    (void)pointerId;
    dispatchTouch(false);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::onUiReady() {
    // The framework reports that its overlay view is configured. Optical
    // capture is gated on the panel driver's UI_READY event instead, which is
    // the point where the pressed icon and HBM are actually scanning. Treating
    // the framework callback as equivalent starts the first capture before the
    // panel has settled.
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::authenticateWithContext(
        int64_t operationId,
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<ICancellationSignal>* out) {
    // AOSP starts authentication before the finger arrives. Reusing a
    // pre-touch UI_READY is only valid on local-HBM panels, where the prompt
    // overlay configures the panel before the touch. Global-HBM panels enable
    // HBM at touch time, so they must reset and wait for the fresh panel
    // event. Screen-off and dozing operations never reuse the latch.
    return authenticateInternal(operationId,
                                shouldReuseUiready(context.displayState), out);
}

ndk::ScopedAStatus BiometricsFpSession::enrollWithContext(
        const HardwareAuthToken& hat,
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<ICancellationSignal>* out) {
    (void)context;
    return enroll(hat, out);
}

ndk::ScopedAStatus BiometricsFpSession::detectInteractionWithContext(
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<ICancellationSignal>* out) {
    (void)context;
    return detectInteraction(out);
}

ndk::ScopedAStatus BiometricsFpSession::onPointerDownWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    return onPointerDown(context.pointerId, static_cast<int32_t>(context.x),
                         static_cast<int32_t>(context.y), context.minor, context.major);
}

ndk::ScopedAStatus BiometricsFpSession::onPointerUpWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    return onPointerUp(context.pointerId);
}

ndk::ScopedAStatus BiometricsFpSession::onContextChanged(
        const aidl::android::hardware::biometrics::common::OperationContext& context) {
    // AOSP starts authentication while the display is dozing. If the display
    // reaches a state whose overlay/HBM is usable before the finger arrives,
    // promote reuse; otherwise keep the touch-time reset. Only authentication
    // operations are allowed to promote reuse.
    if (mContext != nullptr) {
        mContext->updateUireadyDisplayState(
                shouldReuseUiready(context.displayState));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::onPointerCancelWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    (void)context;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus BiometricsFpSession::setIgnoreDisplayTouches(bool shouldIgnore) {
    mIgnoreDisplayTouches = shouldIgnore;
    return ndk::ScopedAStatus::ok();
}

}  // namespace fingerprint
}  // namespace android
