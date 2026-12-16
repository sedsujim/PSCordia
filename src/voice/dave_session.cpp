#include "pscordia/voice/dave_session.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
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
    if (severity == DAVE_LOGGING_SEVERITY_ERROR) {
        PSC_LOG_ERROR("DAVE", std::string(file ? file : "dave") + ":" + std::to_string(line) + " " + (message ? message : ""));
    } else if (severity == DAVE_LOGGING_SEVERITY_WARNING) {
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
    const std::vector<std::string> prevUsers = recognizedUsers_;
    shutdown();
    protocolVersion_ = protocolVersion;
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
        shutdown();
        return false;
    }
    encryptor_ = enc;
    daveEncryptorAssignSsrcToCodec(enc, selfSsrc_, DAVE_CODEC_OPUS);
    daveEncryptorSetPassthroughMode(enc, false);

    active_ = true;
    PSC_LOG_INFO("DAVE", "DAVE session initialized (v" + std::to_string(protocolVersion) + ")");
    return true;
#else
    (void)channelId;
    PSC_LOG_WARN("DAVE", "Built without PSCORDIA_ENABLE_DAVE; voice runs without E2EE");
    return false;
#endif
}

void DaveSession::reset() {
#if PSCORDIA_ENABLE_DAVE
    if (session_) {
        daveSessionReset(static_cast<DAVESessionHandle>(session_));
    }
#endif
}

void DaveSession::shutdown() {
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
    active_ = false;
    protocolVersion_ = 0;
}

void DaveSession::setExternalSender(const uint8_t* data, size_t len) {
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
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return false;
    }
    DAVECommitResultHandle res = daveSessionProcessCommit(static_cast<DAVESessionHandle>(session_), data, len);
    if (!res) {
        return false;
    }
    const bool failed = daveCommitResultIsFailed(res);
    const bool ignored = daveCommitResultIsIgnored(res);
    daveCommitResultDestroy(res);
    if (!failed && !ignored) {
        refreshKeyRatchets();
    }
    return !failed;
#else
    (void)data;
    (void)len;
    return false;
#endif
}

bool DaveSession::processWelcome(const uint8_t* data, size_t len) {
#if PSCORDIA_ENABLE_DAVE
    if (!session_ || !data || len == 0) {
        return false;
    }
    DAVEWelcomeResultHandle res = daveSessionProcessWelcome(static_cast<DAVESessionHandle>(session_), data, len);
    if (!res) {
        return false;
    }
    daveWelcomeResultDestroy(res);
    refreshKeyRatchets();
    return true;
#else
    (void)data;
    (void)len;
    return false;
#endif
}

void DaveSession::refreshKeyRatchets() {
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

bool DaveSession::encryptOpusFrame(uint32_t ssrc,
                                   const uint8_t* opusIn,
                                   size_t opusLen,
                                   std::vector<uint8_t>& outFrame) {
#if PSCORDIA_ENABLE_DAVE
    if (!active_ || !encryptor_) {
        outFrame.assign(opusIn, opusIn + opusLen);
        return true;
    }
    auto enc = static_cast<DAVEEncryptorHandle>(encryptor_);
    const size_t maxOut = daveEncryptorGetMaxCiphertextByteSize(enc, DAVE_MEDIA_TYPE_AUDIO, opusLen);
    outFrame.resize(maxOut);
    size_t written = 0;
    const DAVEEncryptorResultCode rc = daveEncryptorEncrypt(
        enc, DAVE_MEDIA_TYPE_AUDIO, ssrc, opusIn, opusLen, outFrame.data(), outFrame.size(), &written);
    if (rc == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
        outFrame.resize(written);
        return true;
    }
    return false;
#else
    (void)ssrc;
    outFrame.assign(opusIn, opusIn + opusLen);
    return true;
#endif
}

bool DaveSession::decryptOpusFrame(const std::string& senderUserId,
                                   const uint8_t* daveIn,
                                   size_t daveLen,
                                   std::vector<uint8_t>& outOpus) {
#if PSCORDIA_ENABLE_DAVE
    if (!active_) {
        outOpus.assign(daveIn, daveIn + daveLen);
        return true;
    }
    auto it = decryptors_.find(senderUserId);
    if (it == decryptors_.end() || !it->second) {
        return false;
    }
    auto dec = static_cast<DAVEDecryptorHandle>(it->second);
    const size_t maxPlain = daveDecryptorGetMaxPlaintextByteSize(dec, DAVE_MEDIA_TYPE_AUDIO, daveLen);
    outOpus.resize(maxPlain);
    size_t written = 0;
    const DAVEDecryptorResultCode rc = daveDecryptorDecrypt(
        dec, DAVE_MEDIA_TYPE_AUDIO, daveIn, daveLen, outOpus.data(), outOpus.size(), &written);
    if (rc == DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
        outOpus.resize(written);
        return true;
    }
    return false;
#else
    (void)senderUserId;
    outOpus.assign(daveIn, daveIn + daveLen);
    return true;
#endif
}

}  // namespace pscordia
