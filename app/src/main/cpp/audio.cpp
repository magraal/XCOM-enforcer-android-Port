#include "engine.h"
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <android/log.h>
#include <cstring>

namespace xcom {

// OpenSLES interface handles are "pointer to const pointer" types. We store
// the pointee (the SLObjectItf_*) as void* and rebuild the double pointer
// with a small helper whenever we call through it.
// Rebuild an SLObjectItf (pointer-to-pointer) from a stored pointee.
// The temporary lives in a function-local static slot; OpenSLES calls
// are serialized on the audio mutex, so reuse is safe.
static SLObjectItf ObjFromVoid(void* p) {
    static SLObjectItf slot = nullptr;
    slot = reinterpret_cast<SLObjectItf>(p);
    return slot;
}
static SLEngineItf EngineIfaceFromObj(SLObjectItf obj) {
    SLEngineItf iface = nullptr;
    (*obj)->GetInterface(obj, SL_IID_ENGINE, &iface);
    return iface;
}

static void SlesBufferCallback(SLAndroidSimpleBufferQueueItf caller, void* pContext) {
    (void)caller; (void)pContext;
}

bool AudioEngine::Init() {
    if (ready_) return true;
    SLresult res;
    SLObjectItf engineObj = nullptr;
    res = slCreateEngine(&engineObj, 0, nullptr, 0, nullptr, nullptr);
    if (res != SL_RESULT_SUCCESS || !engineObj) {
        Logger::Inst().Log("audio", "slCreateEngine failed");
        return false;
    }
    res = (*engineObj)->Realize(engineObj, SL_BOOLEAN_FALSE);
    if (res != SL_RESULT_SUCCESS) {
        Logger::Inst().Log("audio", "engine Realize failed");
        (*engineObj)->Destroy(engineObj);
        return false;
    }
    engine_ = const_cast<void*>(reinterpret_cast<const void*>(*engineObj));
    SLEngineItf engineIface = EngineIfaceFromObj(engineObj);
    if (!engineIface) return false;
    SLObjectItf mixObj = nullptr;
    res = (*engineIface)->CreateOutputMix(engineIface, &mixObj, 0, nullptr, nullptr);
    if (res != SL_RESULT_SUCCESS || !mixObj) {
        Logger::Inst().Log("audio", "CreateOutputMix failed");
        return false;
    }
    res = (*mixObj)->Realize(mixObj, SL_BOOLEAN_FALSE);
    if (res != SL_RESULT_SUCCESS) {
        Logger::Inst().Log("audio", "mix Realize failed");
        return false;
    }
    outputMix_ = const_cast<void*>(reinterpret_cast<const void*>(*mixObj));
    ready_ = true;
    Logger::Inst().Log("audio", "OpenSLES initialized");
    return true;
}

void AudioEngine::CleanupPlayer(Player* p) {
    if (!p || !p->obj) return;
    SLObjectItf obj = ObjFromVoid(p->obj);
    (*obj)->Destroy(obj);
    p->obj = nullptr;
    p->playIface = nullptr;
    p->bufferQueue = nullptr;
}

void AudioEngine::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& up : players_) CleanupPlayer(up.get());
    players_.clear();
    if (outputMix_) {
        SLObjectItf mix = ObjFromVoid(outputMix_);
        (*mix)->Destroy(mix);
        outputMix_ = nullptr;
    }
    if (engine_) {
        SLObjectItf eng = ObjFromVoid(engine_);
        (*eng)->Destroy(eng);
        engine_ = nullptr;
    }
    ready_ = false;
}

void AudioEngine::PlayWav(const std::vector<uint8_t>& wavData) {
    if (!ready_ || wavData.size() < 44) return;
    if (std::memcmp(wavData.data(), "RIFF", 4) != 0) return;
    if (std::memcmp(wavData.data() + 8, "WAVE", 4) != 0) return;
    uint32_t fmtChannels = 0, fmtRate = 0;
    uint16_t fmtBits = 16;
    size_t dataOff = 0;
    size_t dataSize = 0;
    size_t off = 12;
    while (off + 8 <= wavData.size()) {
        const char* id = reinterpret_cast<const char*>(wavData.data() + off);
        uint32_t chunkSize = ReadU32LE(wavData.data() + off + 4);
        if (std::memcmp(id, "fmt ", 4) == 0 && chunkSize >= 16 && off + 8 + 16 <= wavData.size()) {
            fmtChannels = ReadU16LE(wavData.data() + off + 10);
            fmtRate = ReadU32LE(wavData.data() + off + 12);
            fmtBits = ReadU16LE(wavData.data() + off + 22);
        } else if (std::memcmp(id, "data", 4) == 0) {
            dataOff = off + 8;
            dataSize = chunkSize;
            break;
        }
        off += 8 + chunkSize + (chunkSize & 1u);
    }
    if (dataOff == 0 || dataSize == 0 || fmtRate == 0) return;
    if (dataOff + dataSize > wavData.size()) dataSize = wavData.size() - dataOff;
    (void)fmtBits;

    std::lock_guard<std::mutex> lock(mutex_);
    auto player = std::make_unique<Player>();
    player->sampleRate = fmtRate;
    player->channels = static_cast<uint16_t>(std::max<uint32_t>(fmtChannels, 1));
    player->bits = fmtBits;
    player->pcm.assign(wavData.begin() + static_cast<long>(dataOff),
                       wavData.begin() + static_cast<long>(dataOff + dataSize));

    SLObjectItf engineObj = ObjFromVoid(engine_);
    SLEngineItf engineIface = EngineIfaceFromObj(engineObj);
    if (!engineIface) return;

    SLDataLocator_AndroidSimpleBufferQueue locBufq = {
        SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2};
    SLuint32 speakerMask = SL_SPEAKER_FRONT_LEFT;
    if (player->channels > 1) speakerMask |= SL_SPEAKER_FRONT_RIGHT;
    SLDataFormat_PCM fmtPcm = {
        SL_DATAFORMAT_PCM,
        static_cast<SLuint32>(player->channels),
        static_cast<SLuint32>(player->sampleRate * 1000),
        SL_PCMSAMPLEFORMAT_FIXED_16,
        SL_PCMSAMPLEFORMAT_FIXED_16,
        speakerMask,
        SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource audioSrc = {&locBufq, &fmtPcm};
    SLDataLocator_OutputMix locOutMix = {SL_DATALOCATOR_OUTPUTMIX, ObjFromVoid(outputMix_)};
    SLDataSink audioSnk = {&locOutMix, nullptr};
    const SLInterfaceID ids[2] = {SL_IID_PLAY, SL_IID_BUFFERQUEUE};
    const SLboolean req[2] = {SL_BOOLEAN_TRUE, SL_BOOLEAN_TRUE};
    SLObjectItf playerObj = nullptr;
    SLresult res = (*engineIface)->CreateAudioPlayer(engineIface, &playerObj, &audioSrc, &audioSnk, 2, ids, req);
    if (res != SL_RESULT_SUCCESS || !playerObj) {
        Logger::Inst().Log("audio", "CreateAudioPlayer failed");
        return;
    }
    res = (*playerObj)->Realize(playerObj, SL_BOOLEAN_FALSE);
    if (res != SL_RESULT_SUCCESS) {
        (*playerObj)->Destroy(playerObj);
        return;
    }
    SLPlayItf playIface = nullptr;
    SLAndroidSimpleBufferQueueItf bufQueue = nullptr;
    (*playerObj)->GetInterface(playerObj, SL_IID_PLAY, &playIface);
    (*playerObj)->GetInterface(playerObj, SL_IID_BUFFERQUEUE, &bufQueue);
    if (!playIface || !bufQueue) {
        (*playerObj)->Destroy(playerObj);
        return;
    }
    (*bufQueue)->RegisterCallback(bufQueue, SlesBufferCallback, nullptr);
    player->obj = const_cast<void*>(reinterpret_cast<const void*>(*playerObj));
    player->playIface = const_cast<void*>(reinterpret_cast<const void*>(playIface));
    player->bufferQueue = const_cast<void*>(reinterpret_cast<const void*>(bufQueue));
    res = (*bufQueue)->Enqueue(bufQueue, player->pcm.data(), static_cast<SLuint32>(player->pcm.size()));
    if (res == SL_RESULT_SUCCESS) {
        (*playIface)->SetPlayState(playIface, SL_PLAYSTATE_PLAYING);
    }
    players_.push_back(std::move(player));
    if (players_.size() > 16) {
        CleanupPlayer(players_.front().get());
        players_.erase(players_.begin());
    }
}

void AudioEngine::PlayMusicFile(const std::string& path) {
    Logger::Inst().Log("audio", "music requested (log-only, no decoder in NDK link set): " + path);
}

} // namespace xcom
