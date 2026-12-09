/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpTypes.h"
#include "TaProtocol.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <string>

namespace android {
namespace fingerprint {

// Firmware search paths, tried in order. Recovered from the vendor service.
constexpr const char* kTaFirmwarePaths[] = {
        "/odm/vendor/firmware",
        "/odm/firmware",
        "/vendor/firmware",
};

// Client application (CA) that owns a trusted-application session and
// transports fingerprint commands to it.
class FpCa {
  public:
    explicit FpCa(std::string_view name);
    virtual ~FpCa() = default;

    // Loads the TA identified by `name`. Returns 0 on success.
    int startTa(TaName name);
    // Tears the TA session down.
    int closeTa();

    // Frames and sends a command buffer. On success the response is written
    // back into `buffer` and 0 is returned; otherwise a negative/status code.
    int sendCommand(std::span<uint8_t> buffer);

    // Forwards the HMAC key from the keymaster TA to the fingerprint TA.
    virtual int sendHmacKeyToFpta() = 0;

    // True after a QSEECom transport failure. Commands are rejected until the
    // controller completes an in-process TA recovery.
    bool transportFailed() const {
        return mTransportFailed.load(std::memory_order_acquire);
    }

    // True when the calling thread is inside beginRecovery()/endRecovery().
    // Recovery commands have to bypass the transport gate.
    bool inRecoveryThread() const;

    // Starts/stops an in-process TA restart. beginRecovery() and endRecovery()
    // must be called on the same (recovery) thread. While recovery is active,
    // all commands from other threads fail fast with kTaSendFailed.
    void beginRecovery();
    void endRecovery(bool success);

    // Size of the trailing TA log buffer. FingerprintConfig zeroes this unless
    // persist.vendor.fingerprint.talog enables full TA logging.
    void setExtraLength(uint32_t length) { mExtraLength.store(length, std::memory_order_relaxed); }

    const std::string& name() const { return mName; }

  protected:
    // True when the command running on this thread belongs to the current TA
    // generation. A command queued before beginRecovery() must not be delivered
    // to the restarted TA.
    bool commandGenerationCurrent() const;

    virtual int doStartTa(TaName name) = 0;
    virtual int doCloseTa() = 0;
    virtual int doSendCommand(std::span<uint8_t> buffer) = 0;

    std::string mName;
    // Written by the init/recovery thread, read by command threads.
    std::atomic<bool> mStarted{false};
    std::atomic<uint32_t> mExtraLength{0};
    std::atomic<bool> mTaReady{true};
    std::atomic<bool> mTransportFailed{false};
    std::atomic<uint32_t> mGeneration{0};
};

// Creates the CA implementation selected by `name` ("qsee"). Returns nullptr
// for an unknown backend.
[[nodiscard]] FpCa* createCa(std::string_view name);

}  // namespace fingerprint
}  // namespace android
