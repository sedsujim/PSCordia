#include "pscordia/voice/dave_session.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

#if PSCORDIA_ENABLE_DAVE
#include <dave/dave.h>
#endif

namespace pscordia {

namespace {

#if PSCORDIA_ENABLE_DAVE
void onDaveMlsFailure(const char* source, const char* reason, void* /*userData*/) {
    PSC_LOG_ERROR("DAVE", std::string(source ? source : "mls") + ": " + (reason ? reason : "unknown"));
}

void onDaveLogSink(DAVELoggingSeverity severity, const char* file, int line, const char* message) {
    if (severity != DAVE_LOGGING_SEVERITY_ERROR && severity != DAVE_LOGGING_SEVERITY_WARNING) {
        return;
    }

    static std::atomic<int64_t> windowStartMs{0};
    static std::atomic<int> windowCount{0};

    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t startMs = windowStartMs.load(std::memory_order_relaxed);
    if (nowMs < startMs || (nowMs - startMs) >= 2000) {
        windowStartMs.store(nowMs, std::memory_order_relaxed);
        windowCount.store(1, std::memory_order_relaxed);
    } else if (windowCount.fetch_add(1, std::memory_order_relaxed) >= 6) {
        return;
    }

    if (severity == DAVE_LOGGING_SEVERITY_ERROR) {
        PSC_LOG_ERROR("DAVE", std::string(file ? file : "dave") + ":" + std::to_string(line) + " " + (message ? message : ""));
    } else {
        PSC_LOG_WARN("DAVE", std::string(file ? file : "dave") + ":" + std::to_string(line) + " " + (message ? message : ""));
    }
}
#endif

}  // namespace

DaveSession::~DaveSession() {
    shutdown();
}

bool DaveSession::isCompiledWithDave() {
#if PSCORDIA_ENABLE_DAVE
    return true;
#else
    return false;
#endif
}

uint16_t DaveSession::maxProtocolVersion() {
#if PSCORDIA_ENABLE_DAVE
    return daveMaxSupportedProtocolVersion();
#else
    return 0;
#endif
}

bool DaveSession::init(uint16_t protocolVersion,
                       uint64_t channelId,
                       const std::string& selfUserId,
                       uint32_t selfSsrc) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::vector<std::string> prevUsers = recognizedUsers_;
    shutdownLocked();
    protocolVersion_.store(protocolVersion, std::memory_order_relaxed);
    channelId_ = channelId;
    selfUserId_ = selfUserId;
    selfSsrc_ = selfSsrc;
    recognizedUsers_ = prevUsers;
    if (!selfUserId_.empty() &&
        std::find(recognizedUsers_.begin(), recognizedUsers_.end(), selfUserId_) == recognizedUsers_.end()) {
        recognizedUsers_.push_back(selfUserId_);
    }

#if PSCORDIA_ENABLE_DAVE
    if (protocolVersion == 0) {
        return false;
    }

    daveSetLogSinkCallback(&onDaveLogSink);
    DAVESessionHandle sess = daveSessionCreate(nullptr, nullptr, &onDaveMlsFailure, this);
    if (!sess) {
        PSC_LOG_ERROR("DAVE", "daveSessionCreate failed");
        return false;
    }
    session_ = sess;
    daveSessionInit(sess, protocolVersion, channelId, selfUserId_.c_str());
    for (const auto& uid : recognizedUsers_) {
        if (!uid.empty()) {
            daveSessionAddRecognizedUser(sess, uid.c_str());
        }
    }

    DAVEEncryptorHandle enc = daveEncryptorCreate();
    if (!enc) {
        PSC_LOG_ERROR("DAVE", "daveEncryptorCreate failed");
        shutdownLocked();
        return false;
    }
    encryptor_ = enc;
    daveEncryptorAssignSsrcToCodec(enc, selfSsrc_, DAVE_CODEC_OPUS);
    if (selfVideoSsrc_ != 0) {
        daveEncryptorAssignSsrcToCodec(enc, selfVideoSsrc_, static_cast<DAVECodec>(selfVideoCodec_));
    }
    daveEncryptorSetPassthroughMode(enc, false);

    active_.store(true, std::memory_order_relaxed);
    PSC_LOG_INFO("DAVE", "DAVE session initialized (v" + std::to_string(protocolVersion) + ")");
    return true;
#else
    (void)channelId;
    PSC_LOG_WARN("DAVE", "Built without PSCORDIA_ENABLE_DAVE; voice runs without E2EE");
    return false;
#endif
}

void DaveSession::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        auto sess = static_cast<DAVESessionHandle>(session_);
        daveSessionReset(sess);
        const uint16_t ver = protocolVersion_.load(std::memory_order_relaxed);
        if (ver > 0 && channelId_ != 0 && !selfUserId_.empty()) {
            daveSessionInit(sess, ver, channelId_, selfUserId_.c_str());
            for (const auto& uid : recognizedUsers_) {
                if (!uid.empty()) {
                    daveSessionAddRecognizedUser(sess, uid.c_str());
                }
            }
        }
    }
#endif
}

void DaveSession::setPassthrough(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (encryptor_) {
        daveEncryptorSetPassthroughMode(static_cast<DAVEEncryptorHandle>(encryptor_), enabled);
    }
    for (auto& kv : decryptors_) {
        if (kv.second) {
            daveDecryptorTransitionToPassthroughMode(static_cast<DAVEDecryptorHandle>(kv.second), enabled);
        }
    }
#else
    (void)enabled;
#endif
    active_.store(!enabled, std::memory_order_relaxed);
    PSC_LOG_INFO("DAVE", std::string("DAVE passthrough=") + (enabled ? "1" : "0"));
}

void DaveSession::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    shutdownLocked();
}

void DaveSession::shutdownLocked() {
#if PSCORDIA_ENABLE_DAVE
    for (auto& kv : decryptors_) {
        if (kv.second) {
            daveDecryptorDestroy(static_cast<DAVEDecryptorHandle>(kv.second));
        }
    }
    decryptors_.clear();

    if (encryptor_) {
        daveEncryptorDestroy(static_cast<DAVEEncryptorHandle>(encryptor_));
        encryptor_ = nullptr;
    }
    if (session_) {
        daveSessionDestroy(static_cast<DAVESessionHandle>(session_));
        session_ = nullptr;
    }
#endif
    recognizedUsers_.clear();
    encryptFailLogCount_ = 0;
    active_.store(false, std::memory_order_relaxed);
    protocolVersion_.store(0, std::memory_order_relaxed);
}

void DaveSession::setExternalSender(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (session_ && data && len > 0) {
        daveSessionSetExternalSender(static_cast<DAVESessionHandle>(session_), data, len);
    }
#else
    (void)data;
    (void)len;
#endif
}

void DaveSession::addRecognizedUser(const std::string& userId) {
    if (userId.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), userId) == recognizedUsers_.end()) {
        recognizedUsers_.push_back(userId);
    }
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        daveSessionAddRecognizedUser(static_cast<DAVESessionHandle>(session_), userId.c_str());
    }
#endif
}

void DaveSession::removeRecognizedUser(const std::string& userId) {
    std::lock_guard<std::mutex> lock(mutex_);
    recognizedUsers_.erase(
        std::remove(recognizedUsers_.begin(), recognizedUsers_.end(), userId),
        recognizedUsers_.end());
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        daveSessionRemoveRecognizedUser(static_cast<DAVESessionHandle>(session_), userId.c_str());
    }
    auto it = decryptors_.find(userId);
    if (it != decryptors_.end()) {
        if (it->second) {
            daveDecryptorDestroy(static_cast<DAVEDecryptorHandle>(it->second));
        }
        decryptors_.erase(it);
    }
#endif
}

std::vector<uint8_t> DaveSession::getMarshalledKeyPackage() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint8_t> out;
#if PSCORDIA_ENABLE_DAVE
    if (!session_) {
        return out;
    }
    uint8_t* ptr = nullptr;
    size_t len = 0;
    daveSessionGetMarshalledKeyPackage(static_cast<DAVESessionHandle>(session_), &ptr, &len);
    if (ptr && len > 0) {
        out.assign(ptr, ptr + len);
        daveFree(ptr);
    }
#endif
    return out;
}

std::vector<uint8_t> DaveSession::processProposals(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint8_t> out;
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return out;
    }
    uint8_t* cwPtr = nullptr;
    size_t cwLen = 0;
    daveSessionProcessProposals(static_cast<DAVESessionHandle>(session_), data, len, &cwPtr, &cwLen);
    if (cwPtr && cwLen > 0) {
        out.assign(cwPtr, cwPtr + cwLen);
        daveFree(cwPtr);
    }
#else
    (void)data;
    (void)len;
#endif
    return out;
}

bool DaveSession::processCommit(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return false;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);
    DAVECommitResultHandle res = daveSessionProcessCommit(sess, data, len);
    if (!res) {
        return false;
    }
    const bool failed = daveCommitResultIsFailed(res);
    const bool ignored = daveCommitResultIsIgnored(res);
    if (!failed && !ignored) {
        uint64_t* ids = nullptr;
        size_t idCount = 0;
        daveCommitResultGetRosterMemberIds(res, &ids, &idCount);
        if (ids && idCount > 0) {
            for (size_t i = 0; i < idCount; ++i) {
                const std::string uid = std::to_string(ids[i]);
                if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), uid) == recognizedUsers_.end()) {
                    recognizedUsers_.push_back(uid);
                }
                daveSessionAddRecognizedUser(sess, uid.c_str());
            }
            daveFree(ids);
        }
    }
    daveCommitResultDestroy(res);
    if (!failed && !ignored) {
        refreshKeyRatchetsLocked();
    }
    return !failed;
#else
    (void)data;
    (void)len;
    return false;
#endif
}

bool DaveSession::processWelcome(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return false;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);
    DAVEWelcomeResultHandle res = daveSessionProcessWelcome(sess, data, len);
    if (!res) {
        return false;
    }
    uint64_t* ids = nullptr;
    size_t idCount = 0;
    daveWelcomeResultGetRosterMemberIds(res, &ids, &idCount);
    if (ids && idCount > 0) {
        for (size_t i = 0; i < idCount; ++i) {
            const std::string uid = std::to_string(ids[i]);
            if (std::find(recognizedUsers_.begin(), recognizedUsers_.end(), uid) == recognizedUsers_.end()) {
                recognizedUsers_.push_back(uid);
            }
            daveSessionAddRecognizedUser(sess, uid.c_str());
        }
        daveFree(ids);
    }
    daveWelcomeResultDestroy(res);
    refreshKeyRatchetsLocked();
    return true;
#else
    (void)data;
    (void)len;
    return false;
#endif
}

void DaveSession::refreshKeyRatchetsLocked() {
#if PSCORDIA_ENABLE_DAVE
    if (!session_) {
        return;
    }
    auto sess = static_cast<DAVESessionHandle>(session_);

    if (encryptor_ && !selfUserId_.empty()) {
        DAVEKeyRatchetHandle selfRatchet = daveSessionGetKeyRatchet(sess, selfUserId_.c_str());
        if (selfRatchet) {
            daveEncryptorSetKeyRatchet(static_cast<DAVEEncryptorHandle>(encryptor_), selfRatchet);
            daveKeyRatchetDestroy(selfRatchet);
        }
    }

    for (const auto& uid : recognizedUsers_) {
        if (uid == selfUserId_) {
            continue;
        }
        DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(sess, uid.c_str());
        if (!r) {
            continue;
        }
        DAVEDecryptorHandle dec = nullptr;
        auto it = decryptors_.find(uid);
        if (it == decryptors_.end()) {
            dec = daveDecryptorCreate();
            daveDecryptorTransitionToPassthroughMode(dec, false);
            decryptors_[uid] = dec;
        } else {
            dec = static_cast<DAVEDecryptorHandle>(it->second);
        }
        daveDecryptorTransitionToKeyRatchet(dec, r);
        daveKeyRatchetDestroy(r);
    }
#endif
}

void DaveSession::assignVideoSsrc(uint32_t videoSsrc, int codecId) {
    std::lock_guard<std::mutex> lock(mutex_);
    selfVideoSsrc_ = videoSsrc;
    selfVideoCodec_ = codecId;
#if PSCORDIA_ENABLE_DAVE
    if (encryptor_ && videoSsrc != 0) {
        daveEncryptorAssignSsrcToCodec(
            static_cast<DAVEEncryptorHandle>(encryptor_),
            videoSsrc,
            static_cast<DAVECodec>(codecId));
    }
#else
    (void)videoSsrc;
    (void)codecId;
#endif
}

bool DaveSession::encryptOpusFrame(uint32_t ssrc,
                                   const uint8_t* opusIn,
                                   size_t opusLen,
                                   std::vector<uint8_t>& outFrame) {
    return encryptMediaFrame(0 /* DAVE_MEDIA_TYPE_AUDIO */, ssrc, opusIn, opusLen, outFrame);
}

bool DaveSession::encryptVideoFrame(uint32_t ssrc,
                                    const uint8_t* videoIn,
                                    size_t videoLen,
                                    std::vector<uint8_t>& outFrame) {
    return encryptMediaFrame(1 /* DAVE_MEDIA_TYPE_VIDEO */, ssrc, videoIn, videoLen, outFrame);
}

bool DaveSession::encryptMediaFrame(int mediaType,
                                    uint32_t ssrc,
                                    const uint8_t* inData,
                                    size_t inLen,
                                    std::vector<uint8_t>& outFrame) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!active_.load(std::memory_order_relaxed) || !encryptor_) {
        outFrame.assign(inData, inData + inLen);
        return true;
    }
    auto enc = static_cast<DAVEEncryptorHandle>(encryptor_);
    const DAVEMediaType mt = (mediaType == 1) ? DAVE_MEDIA_TYPE_VIDEO : DAVE_MEDIA_TYPE_AUDIO;
    const size_t maxOut = daveEncryptorGetMaxCiphertextByteSize(enc, mt, inLen);
    outFrame.resize(maxOut);
    size_t written = 0;
    const DAVEEncryptorResultCode rc = daveEncryptorEncrypt(
        enc, mt, ssrc, inData, inLen, outFrame.data(), outFrame.size(), &written);
    if (rc == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
        outFrame.resize(written);
        return true;
    }
    if (encryptFailLogCount_ < 5) {
        ++encryptFailLogCount_;
        PSC_LOG_WARN("DAVE", "daveEncryptorEncrypt failed mt=" + std::to_string(mediaType) +
                     " ssrc=" + std::to_string(ssrc) +
                     " rc=" + std::to_string(static_cast<int>(rc)) +
                     " inLen=" + std::to_string(inLen));
    }
    return false;
#else
    (void)mediaType;
    (void)ssrc;
    outFrame.assign(inData, inData + inLen);
    return true;
#endif
}

bool DaveSession::decryptOpusFrame(const std::string& senderUserId,
                                   const uint8_t* daveIn,
                                   size_t daveLen,
                                   std::vector<uint8_t>& outOpus) {
    return decryptMediaFrame(0 /* DAVE_MEDIA_TYPE_AUDIO */, senderUserId, daveIn, daveLen, outOpus);
}

bool DaveSession::decryptVideoFrame(const std::string& senderUserId,
                                    const uint8_t* daveIn,
                                    size_t daveLen,
                                    std::vector<uint8_t>& outVideo) {
    return decryptMediaFrame(1 /* DAVE_MEDIA_TYPE_VIDEO */, senderUserId, daveIn, daveLen, outVideo);
}

bool DaveSession::decryptMediaFrame(int mediaType,
                                    const std::string& senderUserId,
                                    const uint8_t* daveIn,
                                    size_t daveLen,
                                    std::vector<uint8_t>& outPlain) {
    std::lock_guard<std::mutex> lock(mutex_);
#if PSCORDIA_ENABLE_DAVE
    if (!active_.load(std::memory_order_relaxed)) {
        outPlain.assign(daveIn, daveIn + daveLen);
        return true;
    }

    const DAVEMediaType mt = (mediaType == 1) ? DAVE_MEDIA_TYPE_VIDEO : DAVE_MEDIA_TYPE_AUDIO;
    auto tryDecryptWith = [&](DAVEDecryptorHandle dec) -> bool {
        if (!dec) {
            return false;
        }
        const size_t maxPlain = daveDecryptorGetMaxPlaintextByteSize(dec, mt, daveLen);
        outPlain.resize(maxPlain);
        size_t written = 0;
        const DAVEDecryptorResultCode rc = daveDecryptorDecrypt(
            dec, mt, daveIn, daveLen, outPlain.data(), outPlain.size(), &written);
        if (rc == DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
            outPlain.resize(written);
            return true;
        }
        return false;
    };

    if (!senderUserId.empty()) {
        auto it = decryptors_.find(senderUserId);
        DAVEDecryptorHandle dec = (it != decryptors_.end()) ? static_cast<DAVEDecryptorHandle>(it->second) : nullptr;
        if (!dec && session_) {
            auto sess = static_cast<DAVESessionHandle>(session_);
            daveSessionAddRecognizedUser(sess, senderUserId.c_str());
            DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(sess, senderUserId.c_str());
            if (r) {
                dec = daveDecryptorCreate();
                daveDecryptorTransitionToPassthroughMode(dec, false);
                daveDecryptorTransitionToKeyRatchet(dec, r);
                daveKeyRatchetDestroy(r);
                decryptors_[senderUserId] = dec;
                PSC_LOG_INFO("DAVE", "Created lazy decryptor for user " + senderUserId);
            }
        }
        return tryDecryptWith(dec);
    }

    for (const auto& kv : decryptors_) {
        if (tryDecryptWith(static_cast<DAVEDecryptorHandle>(kv.second))) {
            return true;
        }
    }
    return false;
#else
    (void)mediaType;
    (void)senderUserId;
    outPlain.assign(daveIn, daveIn + daveLen);
    return true;
#endif
}

}  // namespace pscordia
