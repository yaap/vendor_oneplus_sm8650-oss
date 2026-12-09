/*
 * Copyright (C) 2026 The YAAP Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FpCa.h"
#include "QseeCa.h"

#include <android-base/logging.h>
#include <sys/time.h>

#include <cstring>
#include <ctime>

namespace android {
namespace fingerprint {

namespace {
// Set only on the dedicated recovery thread. It lets the restart sequence
// bypass the transport gate while every other thread is rejected.
thread_local bool t_recoveryThread = false;
thread_local uint32_t t_commandGeneration = 0;

// Per-thread cache for the header timestamp. The value is milliseconds since
// local midnight, so the hour/min/sec part only changes once per second;
// localtime_r per command is needless work in a capture sequence.
struct TimestampCache {
    time_t second = -1;
    uint64_t msAtSecondStart = 0;
};
thread_local TimestampCache t_timestampCache;

uint64_t timestampMsSinceMidnight() {
    struct timeval tv = {};
    gettimeofday(&tv, nullptr);
    if (t_timestampCache.second != tv.tv_sec) {
        struct tm tm = {};
        localtime_r(&tv.tv_sec, &tm);
        t_timestampCache.msAtSecondStart =
                static_cast<uint64_t>(tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec) * 1000ULL;
        t_timestampCache.second = tv.tv_sec;
    }
    return t_timestampCache.msAtSecondStart + static_cast<uint64_t>(tv.tv_usec / 1000);
}
}  // namespace

std::string_view taNameToString(TaName name) {
    switch (name) {
        case TaName::UffSpi:
            return "uff_spi";
        case TaName::UffGx:
        case TaName::UffGxAlt:
        case TaName::UffGx2:
            return "uff_gx";
        case TaName::UffJv:
        case TaName::UffJvAlt:
        case TaName::UffJv2:
        case TaName::UffJv3:
        case TaName::UffJv4:
        case TaName::UffJv5:
            return "uff_jv";
        case TaName::UffSilead:
        case TaName::UffSilead2:
            return "uff_silead";
        case TaName::UffEgis:
        case TaName::UffEgis2:
            return "uff_egis";
        case TaName::UffFpc:
            return "uff_fpc";
        case TaName::UffQcom:
            return "uff_qcom";
        case TaName::Max:
            break;
    }
    return {};
}

FpCa::FpCa(std::string_view name) : mName(name) {}

bool FpCa::inRecoveryThread() const {
    return t_recoveryThread;
}

bool FpCa::commandGenerationCurrent() const {
    return t_commandGeneration == mGeneration.load(std::memory_order_acquire);
}

void FpCa::beginRecovery() {
    t_recoveryThread = true;
    // Invalidate every command that passed the gate before this restart. Such
    // a command may still be waiting for the QSEECom mutex; it must fail rather
    // than run against the fresh TA.
    mGeneration.fetch_add(1, std::memory_order_acq_rel);
    mTaReady.store(false, std::memory_order_release);
}

void FpCa::endRecovery(bool success) {
    mTransportFailed.store(!success, std::memory_order_release);
    mTaReady.store(success, std::memory_order_release);
    t_recoveryThread = false;
}

int FpCa::startTa(TaName name) {
    const int ret = doStartTa(name);
    mStarted = (ret == 0);
    if (ret == 0) {
        // A freshly started TA has no failed transport. Without this a
        // recovery attempt that failed once would still look failed on the
        // next attempt even after a clean restart.
        mTransportFailed.store(false, std::memory_order_release);
    }
    return ret;
}

int FpCa::closeTa() {
    if (!mStarted.load(std::memory_order_relaxed)) {
        return 0;
    }
    const int ret = doCloseTa();
    mStarted = false;
    return ret;
}

int FpCa::sendCommand(std::span<uint8_t> buffer) {
    if (buffer.empty()) {
        return -1;
    }
    // Capture the TA generation before the readiness gate. A command that
    // entered before a restart must stay marked stale even if the recovery
    // finishes before it reaches the transport, or it would run against the
    // restarted TA with state from the old session.
    t_commandGeneration = mGeneration.load(std::memory_order_acquire);
    if (!inRecoveryThread() &&
        (!mTaReady.load(std::memory_order_acquire) ||
         mTransportFailed.load(std::memory_order_acquire))) {
        return kTaSendFailed;
    }
    if (!mStarted.load(std::memory_order_relaxed)) {
        LOG(ERROR) << "FpCa: TA not loaded";
        return 0x2784;
    }

    // Fill the header fields owned by the transport layer.
    const uint64_t timestamp = timestampMsSinceMidnight();

    const uint32_t length = static_cast<uint32_t>(buffer.size());
    const uint32_t extraLength = mExtraLength.load(std::memory_order_relaxed);
    memcpy(buffer.data() + 0x10, &timestamp, sizeof(timestamp));
    memcpy(buffer.data() + 0x18, &length, sizeof(length));
    memcpy(buffer.data() + 0x1c, &extraLength, sizeof(extraLength));

    return doSendCommand(buffer);
}

FpCa* createCa(std::string_view name) {
    if (name == "qsee") {
        return new QseeCa();
    }
    LOG(ERROR) << "createCa: unsupported CA backend '" << name << "'";
    return {};
}

}  // namespace fingerprint
}  // namespace android
