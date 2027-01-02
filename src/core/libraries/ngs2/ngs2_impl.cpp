// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2027-01-01.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/ngs2/ngs2_error.h"
#include "core/libraries/ngs2/ngs2_impl.h"
#include "core/libraries/ngs2/ngs2_mastering.h"
#include "core/libraries/ngs2/ngs2_reverb.h"
#include "core/libraries/ngs2/ngs2_runtime.h"
#include "core/libraries/ngs2/ngs2_sampler.h"
#include "core/libraries/ngs2/ngs2_submixer.h"

namespace Libraries::Ngs2::Impl {
namespace {

enum class HandleType { System, Rack, Voice };

enum class RackId : u32 {
    Sampler = 0x1000,
    Submixer = 0x2000,
    Reverb = 0x2001,
    Mastering = 0x3000,
    CustomSampler = 0x4001,
    CustomSubmixer = 0x4002,
    CustomMastering = 0x4003,
};

enum class RackType : u32 { Sampler = 0, Effect = 1, Mastering = 2 };

enum class RenderWaveformType : u32 {
    PcmI16LittleEndian = 0x12,
    PcmI16BigEndian = 0x13,
    PcmF32LittleEndian = 0x18,
    PcmF32BigEndian = 0x19,
};

constexpr u32 MinGrainSamples = 64;
constexpr u32 MaxGrainSamples = 1024;
constexpr u32 FirmwareRackOptionFlags = 0xc0000000;

constexpr u32 StateFlagInUse = 1;
constexpr u32 StateFlagPlaying = 2;
constexpr u32 StateFlagPaused = 4;
constexpr u32 StateFlagStopped = 8;

struct Voice {
    OrbisNgs2Handle handle{};
    u32 state{};
};

struct RackConfig {
    OrbisNgs2RackOption option{};
    RackId id{};
    RackType type{};
    u32 maxChannels{8};
    u32 maxInputs{1};
    u32 maxChannelWorks{};
    std::array<u32, 9> extra{};
    u32 customId{}; ///< Rack id the game asked for, when it is a custom rack
};

struct System {
    std::recursive_mutex mutex;
    bool alive{true};
    OrbisNgs2Handle handle{};
    OrbisNgs2ContextBufferInfo buffer{};
    OrbisNgs2BufferFreeHandler freeHandler{};
    OrbisNgs2SystemInfo* info{};
    uintptr_t userData{};
    std::vector<OrbisNgs2Handle> racks;
};

struct Rack {
    std::shared_ptr<System> system;
    bool alive{true};
    OrbisNgs2Handle handle{};
    OrbisNgs2ContextBufferInfo buffer{};
    OrbisNgs2BufferFreeHandler freeHandler{};
    RackConfig config{};
    OrbisNgs2RackInfo* info{};
    Voice* voices{};
    std::vector<VoiceRuntime> runtime;
    uintptr_t userData{};
};

struct HandleEntry {
    HandleType type{};
    std::shared_ptr<System> system;
    std::shared_ptr<Rack> rack;
    u32 voiceIndex{};
};

std::mutex registryMutex;
std::unordered_map<OrbisNgs2Handle, HandleEntry> handles;
OrbisNgs2Handle nextHandle{1};
u32 nextUid{1};

HandleEntry FindHandle(OrbisNgs2Handle handle, HandleType type) {
    std::scoped_lock lock{registryMutex};
    const auto it = handles.find(handle);
    return it != handles.end() && it->second.type == type ? it->second : HandleEntry{};
}

struct LockedHandle {
    HandleEntry entry;
    std::unique_lock<std::recursive_mutex> lock;

    LockedHandle(OrbisNgs2Handle handle, HandleType type) : entry{FindHandle(handle, type)} {
        if (entry.system) {
            lock = std::unique_lock{entry.system->mutex};
        }
    }

    explicit operator bool() const {
        return entry.system && (entry.rack ? entry.rack->alive : entry.system->alive);
    }
};

OrbisNgs2Handle InsertHandle(HandleEntry entry) {
    std::scoped_lock lock{registryMutex};
    const auto handle = nextHandle++;
    handles.emplace(handle, std::move(entry));
    return handle;
}

u32 AllocateUid() {
    std::scoped_lock lock{registryMutex};
    return nextUid++;
}

template <typename T>
size_t StorageSize(size_t count = 1) {
    return count ? sizeof(T) * count + alignof(T) - 1 : 0;
}

class BufferArena {
public:
    explicit BufferArena(const OrbisNgs2ContextBufferInfo& buffer)
        : current{buffer.hostBuffer}, remaining{buffer.hostBufferSize} {}

    template <typename T>
    T* Allocate(size_t count = 1) {
        if (!count) {
            return nullptr;
        }

        const size_t bytes = count * sizeof(T);
        auto* allocation = static_cast<T*>(std::align(alignof(T), bytes, current, remaining));
        if (!allocation) {
            return nullptr;
        }

        current = reinterpret_cast<u8*>(allocation) + bytes;
        remaining -= bytes;
        std::uninitialized_value_construct_n(allocation, count);
        return allocation;
    }

private:
    void* current;
    size_t remaining;
};

bool ValidGrain(u32 grain) {
    return grain >= MinGrainSamples && grain <= MaxGrainSamples && grain % MinGrainSamples == 0;
}

bool ValidSampleRate(u32 rate) {
    constexpr std::array rates{11025u, 12000u, 22050u, 24000u,  44100u,
                               48000u, 88200u, 96000u, 176400u, 192000u};
    return std::ranges::find(rates, rate) != rates.end();
}

s32 ReadSystemOption(const OrbisNgs2SystemOption* option, OrbisNgs2SystemOption& result) {
    result = {sizeof(result), "", 0, 512, 256, 48000, {}};

    if (option) {
        if (option->size != sizeof(*option)) {
            return ORBIS_NGS2_ERROR_INVALID_OPTION_SIZE;
        }

        result = *option;
    }

    if (!ValidGrain(result.maxGrainSamples)) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_GRAIN_SAMPLES;
    }

    if (!ValidGrain(result.numGrainSamples)) {
        return ORBIS_NGS2_ERROR_INVALID_NUM_GRAIN_SAMPLES;
    }

    if (!ValidSampleRate(result.sampleRate)) {
        return ORBIS_NGS2_ERROR_INVALID_SAMPLE_RATE;
    }

    return ORBIS_OK;
}

s32 ReadRackOption(u32 rackId, const OrbisNgs2RackOption* option, RackConfig& result);

// Custom racks are approximated by the built-in rack of the same kind. Only the common option
// header is read; the module list that follows it is ignored.
s32 ReadCustomRackOption(u32 rackId, const OrbisNgs2RackOption* option, RackConfig& result) {
    const auto custom = static_cast<RackId>(rackId);
    const auto base_id = custom == RackId::CustomSampler     ? RackId::Sampler
                         : custom == RackId::CustomSubmixer ? RackId::Submixer
                                                            : RackId::Mastering;
    const auto status = ReadRackOption(static_cast<u32>(base_id), nullptr, result);
    if (status < 0) {
        return status;
    }
    result.customId = rackId;
    if (!option) {
        return ORBIS_OK;
    }
    if (option->size < sizeof(*option)) {
        return ORBIS_NGS2_ERROR_INVALID_OPTION_SIZE;
    }

    auto& base = result.option;
    std::copy_n(option->name, sizeof(base.name), base.name);
    if (ValidGrain(option->maxGrainSamples)) {
        base.maxGrainSamples = option->maxGrainSamples;
    }
    const u32 voice_limit = base_id == RackId::Mastering ? 256 : 1024;
    base.maxVoices = std::clamp<u32>(option->maxVoices, 1, voice_limit);
    if (base_id != RackId::Sampler) {
        base.maxInputDelayBlocks = std::clamp<u32>(option->maxInputDelayBlocks, 1, 1024);
    }
    if (base_id != RackId::Mastering) {
        base.maxMatrices = std::clamp<u32>(option->maxMatrices, 1, 16);
        base.maxPorts = std::clamp<u32>(option->maxPorts, 1, 16);
    }

    if (base_id == RackId::Sampler) {
        result.extra[0] = result.extra[5] = result.extra[6] = base.maxVoices;
        result.maxChannelWorks = base.maxVoices;
    } else {
        result.maxChannelWorks = base.maxVoices * result.maxChannels;
    }
    return ORBIS_OK;
}

s32 ReadRackOption(u32 rackId, const OrbisNgs2RackOption* option, RackConfig& result) {
    result = {};
    const auto id = static_cast<RackId>(rackId);
    result.id = id;

    switch (id) {
    case RackId::Sampler:
        result.type = RackType::Sampler;
        result.option = {sizeof(OrbisNgs2RackOption), "", 0, 512, 256, 0, 1, 8, {}};
        result.extra = {256, 0, 4, 4, 8, 256, 256, 0, 8};
        break;
    case RackId::Submixer:
        result.type = RackType::Effect;
        result.option = {sizeof(OrbisNgs2RackOption), "", 0, 512, 1, 1, 1, 8, {}};
        result.extra = {8, 4, 8, 1, 8};
        break;
    case RackId::Reverb:
        result.type = RackType::Effect;
        result.option = {sizeof(OrbisNgs2RackOption), "", 0, 512, 1, 0, 1, 8, {}};
        result.extra = {8, 1};
        break;
    case RackId::Mastering:
        result.type = RackType::Mastering;
        result.option = {sizeof(OrbisNgs2RackOption), "", 0, 512, 2, 1, 0, 0, {}};
        result.extra = {8, 8};
        break;
    case RackId::CustomSampler:
    case RackId::CustomSubmixer:
    case RackId::CustomMastering:
        LOG_WARNING(Lib_Ngs2, "Custom rack {:#x} is approximated, option size {:#x}", rackId,
                    option ? option->size : 0);
        return ReadCustomRackOption(rackId, option, result);
    default:
        return ORBIS_NGS2_ERROR_INVALID_RACK_ID;
    }

    if (option) {
        if (option->size < sizeof(*option)) {
            return ORBIS_NGS2_ERROR_INVALID_OPTION_SIZE;
        }

        if (option->flags & ~FirmwareRackOptionFlags) {
            return ORBIS_NGS2_ERROR_INVALID_OPTION_FLAG;
        }

        const size_t extendedSize = id == RackId::Sampler    ? sizeof(OrbisNgs2SamplerRackOption)
                                    : id == RackId::Submixer ? sizeof(OrbisNgs2SubmixerRackOption)
                                    : id == RackId::Reverb   ? sizeof(OrbisNgs2ReverbRackOption)
                                                             : sizeof(OrbisNgs2MasteringRackOption);
        if (option->size != extendedSize) {
            return ORBIS_NGS2_ERROR_INVALID_OPTION_SIZE;
        }

        result.option = *option;

        const size_t count = id == RackId::Sampler ? 9 : id == RackId::Submixer ? 5 : 2;
        std::memcpy(result.extra.data(), reinterpret_cast<const u8*>(option) + sizeof(*option),
                    count * sizeof(u32));
    }

    const auto& base = result.option;
    if (id == RackId::Sampler && !option) {
        auto& maxChannelWorks = result.extra[0];
        auto& maxAtrac9Decoders = result.extra[5];
        auto& maxAtrac9ChannelWorks = result.extra[6];

        maxChannelWorks = base.maxVoices;
        maxAtrac9Decoders = base.maxVoices;
        maxAtrac9ChannelWorks = base.maxVoices;
    }

    if (!ValidGrain(base.maxGrainSamples)) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_GRAIN_SAMPLES;
    }

    const u32 maxVoices = id == RackId::Mastering ? 256 : id == RackId::Reverb ? 16 : 1024;
    if (!base.maxVoices || base.maxVoices > maxVoices) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_VOICES;
    }

    // DOA Xtreme 3 asks about a rack with a delay value this check used to refuse, then shuts its
    // sound system down and crashes. Nothing here depends on the value, so only bound it.
    if (base.maxInputDelayBlocks > 1024) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_INPUT_DELAY_BLOCKS;
    }

    if (id == RackId::Mastering ? base.maxMatrices != 0
                                : (base.maxMatrices < 1 || base.maxMatrices > 16)) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_MATRICES;
    }

    if (id == RackId::Mastering ? base.maxPorts != 0 : (base.maxPorts < 1 || base.maxPorts > 16)) {
        return ORBIS_NGS2_ERROR_INVALID_MAX_PORTS;
    }

    const auto range = [](u32 value, u32 min, u32 max, s32 error) {
        return value >= min && value <= max ? ORBIS_OK : error;
    };

    const auto& extra = result.extra;
    if (id == RackId::Sampler) {
        const auto maxChannelWorks = extra[0];
        const auto maxCodecCaches = extra[1];
        const auto maxWaveformBlocks = extra[2];
        const auto maxEnvelopePoints = extra[3];
        const auto maxFilters = extra[4];
        const auto maxAtrac9Decoders = extra[5];
        const auto maxAtrac9ChannelWorks = extra[6];
        const auto maxAjmAtrac9Decoders = extra[7];
        const auto numPeakMeterBlocks = extra[8];

        result.maxInputs = 0;
        result.maxChannelWorks = maxChannelWorks;

        for (auto error :
             {range(result.maxChannelWorks, base.maxVoices, 8 * base.maxVoices,
                    ORBIS_NGS2_ERROR_INVALID_MAX_CHANNEL_WORKS),
              range(maxWaveformBlocks, 1, 16, ORBIS_NGS2_ERROR_INVALID_MAX_WAVEFORM_BLOCKS),
              range(maxEnvelopePoints, 0, 16, ORBIS_NGS2_ERROR_INVALID_MAX_ENVELOPE_POINTS),
              range(maxFilters, 0, 16, ORBIS_NGS2_ERROR_INVALID_MAX_FILTERS),
              range(maxAtrac9Decoders, 0, base.maxVoices,
                    ORBIS_NGS2_ERROR_INVALID_MAX_ATRAC9_DECODERS),
              range(maxAjmAtrac9Decoders, 0, std::min(32u, base.maxVoices),
                    ORBIS_NGS2_ERROR_INVALID_MAX_ATRAC9_DECODERS),
              range(numPeakMeterBlocks, 1, 256, ORBIS_NGS2_ERROR_INVALID_NUM_PEAKMETER_BLOCKS)}) {
            if (error < 0) {
                return error;
            }
        }

        if (maxAtrac9Decoders &&
            range(maxAtrac9ChannelWorks, maxAtrac9Decoders, 8 * maxAtrac9Decoders,
                  ORBIS_NGS2_ERROR_INVALID_MAX_ATRAC9_CHANNEL_WORKS) < 0) {
            return ORBIS_NGS2_ERROR_INVALID_MAX_ATRAC9_CHANNEL_WORKS;
        }

        if (maxAjmAtrac9Decoders && range(maxCodecCaches, 10, 8 * maxAjmAtrac9Decoders,
                                          ORBIS_NGS2_ERROR_INVALID_MAX_CODEC_CACHES) < 0) {
            return ORBIS_NGS2_ERROR_INVALID_MAX_CODEC_CACHES;
        }
    } else {
        const auto maxChannels = extra[0];
        const auto maxInputs = id == RackId::Submixer ? extra[3] : 1;

        result.maxChannels = maxChannels;
        result.maxInputs = maxInputs;
        result.maxChannelWorks = base.maxVoices * maxChannels;

        if (maxChannels < 1 || maxChannels > 8) {
            return ORBIS_NGS2_ERROR_INVALID_MAX_CHANNELS;
        }

        if (id == RackId::Reverb) {
            const auto reverbSize = extra[1];
            if (reverbSize > 1) {
                return ORBIS_NGS2_ERROR_INVALID_REVERB_SIZE;
            }
        }

        if (id == RackId::Submixer) {
            const auto maxEnvelopePoints = extra[1];
            const auto maxFilters = extra[2];

            if (maxEnvelopePoints > 16) {
                return ORBIS_NGS2_ERROR_INVALID_MAX_ENVELOPE_POINTS;
            }

            if (maxFilters > 16) {
                return ORBIS_NGS2_ERROR_INVALID_MAX_FILTERS;
            }

            if (maxInputs < 1 || maxInputs > 2) {
                return ORBIS_NGS2_ERROR_INVALID_MAX_INPUTS;
            }
        }

        if (id != RackId::Reverb) {
            const auto numPeakMeterBlocks = id == RackId::Mastering ? extra[1] : extra[4];
            if (numPeakMeterBlocks < 1 || numPeakMeterBlocks > 256) {
                return ORBIS_NGS2_ERROR_INVALID_NUM_PEAKMETER_BLOCKS;
            }
        }
    }

    return ORBIS_OK;
}

size_t SystemBufferSize(const OrbisNgs2SystemOption& option) {
    return StorageSize<OrbisNgs2SystemInfo>() + StorageSize<float>(32 * option.maxGrainSamples);
}

size_t RackBufferSize(const RackConfig& config) {
    return StorageSize<OrbisNgs2RackInfo>() + StorageSize<Voice>(config.option.maxVoices);
}

s32 ValidateBuffer(const OrbisNgs2ContextBufferInfo& info, size_t required) {
    if (!info.hostBuffer) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    }

    return info.hostBufferSize < required ? ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE : ORBIS_OK;
}

void QueryBuffer(OrbisNgs2ContextBufferInfo& buffer, size_t size) {
    buffer.hostBuffer = nullptr;
    buffer.hostBufferSize = size;
    std::ranges::fill(buffer.reserved, 0);
}

struct ReleasedBuffer {
    OrbisNgs2ContextBufferInfo buffer;
    OrbisNgs2BufferFreeHandler freeHandler;

    void Release(OrbisNgs2ContextBufferInfo* outInfo = nullptr) {
        if (freeHandler) {
            freeHandler(&buffer);
        }

        if (outInfo) {
            *outInfo = buffer;
        }
    }
};

ReleasedBuffer RemoveRack(const std::shared_ptr<Rack>& rack) {
    rack->alive = false;

    {
        std::scoped_lock lock{registryMutex};
        for (u32 i = 0; i < rack->config.option.maxVoices; ++i) {
            handles.erase(rack->voices[i].handle);
        }

        handles.erase(rack->handle);
    }

    std::erase(rack->system->racks, rack->handle);
    if (rack->system->alive) {
        rack->system->info->rackCount = static_cast<u32>(rack->system->racks.size());
    }

    return {rack->buffer, rack->freeHandler};
}

s32 CreateSystem(const OrbisNgs2SystemOption& option, const OrbisNgs2ContextBufferInfo& buffer,
                 OrbisNgs2BufferFreeHandler freeHandler, OrbisNgs2Handle* outHandle) try {
    const auto result = ValidateBuffer(buffer, SystemBufferSize(option));
    if (result < 0) {
        return result;
    }

    auto system = std::make_shared<System>();
    std::scoped_lock lock{system->mutex};

    BufferArena arena{buffer};
    system->info = arena.Allocate<OrbisNgs2SystemInfo>();
    arena.Allocate<float>(32 * option.maxGrainSamples);
    system->buffer = buffer;
    system->freeHandler = freeHandler;

    auto& info = *system->info;
    std::copy_n(option.name, sizeof(info.name), info.name);
    info.name[sizeof(info.name) - 1] = 0;
    info.bufferInfo = buffer;
    info.uid = AllocateUid();
    info.stateFlags = StateFlagInUse;
    info.minGrainSamples = MinGrainSamples;
    info.maxGrainSamples = option.maxGrainSamples;
    info.sampleRate = option.sampleRate;
    info.numGrainSamples = option.numGrainSamples;

    system->handle = InsertHandle({HandleType::System, system});
    info.systemHandle = system->handle;
    *outHandle = system->handle;
    return ORBIS_OK;
} catch (const std::bad_alloc&) {
    return ORBIS_NGS2_ERROR_EMPTY_BUFFER;
}

void ResetVoicePorts(const Rack& rack, VoiceRuntime& runtime) {
    runtime.ports.assign(rack.config.option.maxPorts, VoicePort{});
    runtime.matrices.assign(rack.config.option.maxMatrices, {});
}

s32 CreateRack(const std::shared_ptr<System>& system, const RackConfig& config,
               const OrbisNgs2ContextBufferInfo& buffer, OrbisNgs2BufferFreeHandler freeHandler,
               OrbisNgs2Handle* outHandle) {
    if (!system->alive) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    const auto result = ValidateBuffer(buffer, RackBufferSize(config));
    if (result < 0) {
        return result;
    }

    std::shared_ptr<Rack> rack;
    try {
        rack = std::make_shared<Rack>();
        rack->system = system;
        rack->buffer = buffer;
        rack->config = config;
        rack->freeHandler = freeHandler;

        BufferArena arena{buffer};
        rack->info = arena.Allocate<OrbisNgs2RackInfo>();
        rack->voices = arena.Allocate<Voice>(config.option.maxVoices);
        if (config.type == RackType::Sampler || config.type == RackType::Effect ||
            config.type == RackType::Mastering) {
            rack->runtime.resize(config.option.maxVoices);
            for (auto& runtime : rack->runtime) {
                ResetVoicePorts(*rack, runtime);
            }
        }

        auto& info = *rack->info;
        std::copy_n(config.option.name, sizeof(info.name), info.name);
        info.name[sizeof(info.name) - 1] = 0;
        info.bufferInfo = buffer;
        info.ownerSystemHandle = system->handle;
        info.type = static_cast<u32>(config.type);
        info.rackId = config.customId ? config.customId : static_cast<u32>(config.id);
        info.uid = AllocateUid();
        info.stateFlags = StateFlagInUse;
        info.minGrainSamples = MinGrainSamples;
        info.maxGrainSamples = config.option.maxGrainSamples;
        info.maxVoices = config.option.maxVoices;
        info.maxChannelWorks = config.maxChannelWorks;
        info.maxInputs = config.maxInputs;
        info.maxMatrices = config.option.maxMatrices;
        info.maxPorts = config.option.maxPorts;

        rack->handle = InsertHandle({HandleType::Rack, system, rack});
        info.rackHandle = rack->handle;
        for (u32 i = 0; i < config.option.maxVoices; ++i) {
            rack->voices[i].handle = InsertHandle({HandleType::Voice, system, rack, i});
        }

        system->racks.push_back(rack->handle);
        system->info->rackCount = static_cast<u32>(system->racks.size());
        *outHandle = rack->handle;
        return ORBIS_OK;
    } catch (const std::bad_alloc&) {
        if (rack && rack->handle) {
            std::scoped_lock lock{registryMutex};
            for (u32 i = 0; i < config.option.maxVoices; ++i) {
                handles.erase(rack->voices[i].handle);
            }

            handles.erase(rack->handle);
        }

        return ORBIS_NGS2_ERROR_EMPTY_BUFFER;
    }
}

const OrbisNgs2VoiceParamHeader* NextParam(const OrbisNgs2VoiceParamHeader* header) {
    return header->next ? reinterpret_cast<const OrbisNgs2VoiceParamHeader*>(
                              reinterpret_cast<const u8*>(header) + header->next)
                        : nullptr;
}

template <typename T>
const T& ParamAs(const OrbisNgs2VoiceParamHeader& header) {
    return reinterpret_cast<const T&>(header);
}

s32 ApplyVoiceEvent(const HandleEntry& entry, u32 eventId) {
    if (eventId > static_cast<u32>(VoiceEvent::Resume)) {
        return ORBIS_NGS2_ERROR_INVALID_EVENT_TYPE;
    }

    auto& rack = *entry.rack;
    auto& runtime = rack.runtime[entry.voiceIndex];
    auto& state = rack.voices[entry.voiceIndex].state;
    const bool isSampler = rack.config.id == RackId::Sampler;
    const bool isSetup = isSampler ? runtime.sampler.IsSetup() : runtime.mastering.IsSetup();
    const auto event = static_cast<VoiceEvent>(eventId);

    if (event == VoiceEvent::Play && !isSetup) {
        return ORBIS_NGS2_ERROR_UNINIT_VOICE;
    }
    if (!isSetup) {
        return ORBIS_OK;
    }

    switch (event) {
    case VoiceEvent::Play:
        if (isSampler) {
            runtime.sampler.playing = true;
            runtime.sampler.paused = false;
        } else {
            runtime.mastering.playing = true;
        }
        break;
    case VoiceEvent::Stop:
    case VoiceEvent::StopImmediately:
        if (isSampler) {
            runtime.sampler.Stop();
        } else {
            runtime.mastering.playing = false;
        }
        break;
    case VoiceEvent::Kill:
        if (isSampler) {
            runtime.sampler.Reset();
        } else {
            runtime.mastering.Reset();
        }
        ResetVoicePorts(rack, runtime);
        state = 0;
        break;
    case VoiceEvent::Pause:
        if (isSampler) {
            runtime.sampler.paused = true;
        } else {
            runtime.mastering.playing = false;
        }
        break;
    case VoiceEvent::Resume:
        if (isSampler) {
            runtime.sampler.paused = false;
        } else {
            runtime.mastering.playing = true;
        }
        break;
    }
    return ORBIS_OK;
}

s32 ApplyVoiceParam(const HandleEntry& entry, const OrbisNgs2VoiceParamHeader& header) {
    auto& rack = *entry.rack;
    auto& runtime = rack.runtime[entry.voiceIndex];
    auto& state = rack.voices[entry.voiceIndex].state;
    const u32 maxPorts = rack.config.option.maxPorts;
    const auto sizeIs = [&](size_t size) { return header.size == size; };

    // Custom racks number their module parameters by rack id (0x4001nnnn for a custom sampler),
    // with the same low half as the built-in rack (0x1000nnnn).
    u32 param_id = header.id;
    if (rack.config.customId && (param_id >> 16) == rack.config.customId) {
        param_id = (static_cast<u32>(rack.config.id) << 16) | (param_id & 0xffff);
    }

    // The reverb rack numbers its setup 0x20010000, under its own rack id.
    if (rack.config.id == RackId::Reverb && param_id == 0x20010000) {
        param_id = static_cast<u32>(VoiceParamId::SubmixerSetup);
    }

    switch (static_cast<VoiceParamId>(param_id)) {
    case VoiceParamId::MatrixLevels: {
        if (!sizeIs(sizeof(OrbisNgs2VoiceMatrixLevelsParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2VoiceMatrixLevelsParam>(header);
        if (param.matrixId >= runtime.matrices.size() || param.numLevels == 0 ||
            param.numLevels > ORBIS_NGS2_MAX_MATRIX_LEVELS) {
            return ORBIS_NGS2_ERROR_INVALID_NUM_MATRIX_LEVELS;
        }
        if (!param.aLevel) {
            return ORBIS_NGS2_ERROR_INVALID_MATRIX_LEVEL_ADDRESS;
        }
        runtime.matrices[param.matrixId].assign(param.aLevel, param.aLevel + param.numLevels);
        return ORBIS_OK;
    }
    case VoiceParamId::PortVolume: {
        if (!sizeIs(sizeof(OrbisNgs2VoicePortVolumeParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2VoicePortVolumeParam>(header);
        if (param.port >= runtime.ports.size()) {
            return ORBIS_NGS2_ERROR_INVALID_PORT_INDEX;
        }
        runtime.ports[param.port].volume = std::clamp(param.level, -4.0f, 4.0f);
        return ORBIS_OK;
    }
    case VoiceParamId::PortMatrix: {
        if (!sizeIs(sizeof(OrbisNgs2VoicePortMatrixParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2VoicePortMatrixParam>(header);
        if (param.port >= runtime.ports.size()) {
            return ORBIS_NGS2_ERROR_INVALID_PORT_INDEX;
        }
        runtime.ports[param.port].matrixId = param.matrixId;
        return ORBIS_OK;
    }
    case VoiceParamId::PortDelay: {
        if (!sizeIs(sizeof(OrbisNgs2VoicePortDelayParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2VoicePortDelayParam>(header);
        if (param.port >= runtime.ports.size()) {
            return ORBIS_NGS2_ERROR_INVALID_PORT_INDEX;
        }
        runtime.ports[param.port].delaySamples = std::min(param.numSamples, 0xFFFFu);
        return ORBIS_OK;
    }
    case VoiceParamId::Patch: {
        if (!sizeIs(sizeof(OrbisNgs2VoicePatchParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2VoicePatchParam>(header);
        if (param.port >= maxPorts || param.port >= runtime.ports.size()) {
            return ORBIS_NGS2_ERROR_INVALID_PORT_INDEX;
        }
        OrbisNgs2Handle resolvedDest = param.destHandle;
        if (resolvedDest && !FindHandle(resolvedDest, HandleType::Voice).rack) {
            const auto rackDest = FindHandle(resolvedDest, HandleType::Rack);
            if (rackDest.rack && !rackDest.rack->runtime.empty()) {
                const u32 idx =
                    param.destInputId < rackDest.rack->runtime.size() ? param.destInputId : 0;
                resolvedDest = rackDest.rack->voices[idx].handle;
            } else {
                return ORBIS_NGS2_ERROR_INVALID_PATCH;
            }
        }
        if (resolvedDest != 0) {
            runtime.ports[param.port].destHandle = resolvedDest;
            runtime.ports[param.port].destInputId = param.destInputId;
        }
        return ORBIS_OK;
    }
    case VoiceParamId::Event: {
        if (!sizeIs(sizeof(OrbisNgs2VoiceEventParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        return ApplyVoiceEvent(entry, ParamAs<OrbisNgs2VoiceEventParam>(header).eventId);
    }
    case VoiceParamId::Callback: {
        if (!sizeIs(sizeof(OrbisNgs2VoiceCallbackParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        LOG_WARNING(Lib_Ngs2, "Voice callbacks are not implemented");
        return ORBIS_OK;
    }
    case VoiceParamId::SamplerSetup: {
        if (rack.config.id != RackId::Sampler) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        if (!sizeIs(sizeof(OrbisNgs2SamplerVoiceSetupParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto result =
            runtime.sampler.Setup(ParamAs<OrbisNgs2SamplerVoiceSetupParam>(header).format);
        if (result >= 0) {
            state |= StateFlagInUse;
        }
        return result;
    }
    case VoiceParamId::SamplerWaveformBlocks: {
        if (rack.config.id != RackId::Sampler) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        if (!sizeIs(sizeof(OrbisNgs2SamplerVoiceWaveformBlocksParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto& param = ParamAs<OrbisNgs2SamplerVoiceWaveformBlocksParam>(header);
        return runtime.sampler.AddBlocks(param.data, param.numBlocks, param.aBlock, param.flags);
    }
    case VoiceParamId::SamplerPitch: {
        if (rack.config.id != RackId::Sampler) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        if (!sizeIs(sizeof(OrbisNgs2SamplerVoicePitchParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        runtime.sampler.SetPitch(ParamAs<OrbisNgs2SamplerVoicePitchParam>(header).ratio);
        return ORBIS_OK;
    }
    case VoiceParamId::SubmixerSetup: {
        if (rack.config.id != RackId::Submixer && rack.config.id != RackId::Reverb) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        // Setup parameters of custom and reverb racks are longer than the submixer one and
        // differ in what follows the channel count, which is all that is used here.
        if (header.size < sizeof(OrbisNgs2SubmixerVoiceSetupParam)) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        u32 channels = ParamAs<OrbisNgs2SubmixerVoiceSetupParam>(header).numIoChannels;
        if (channels < 1 || channels > MaxVoiceChannels) {
            LOG_WARNING(Lib_Ngs2, "Bus setup {:#x} of size {} names {} channels, using 8",
                        header.id, header.size, channels);
            channels = MaxVoiceChannels;
        }
        const auto result = runtime.mastering.Setup(channels);
        if (result >= 0) {
            state |= StateFlagInUse;
        }
        return result;
    }
    case VoiceParamId::MasteringSetup: {
        if (rack.config.id != RackId::Mastering) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        if (!sizeIs(sizeof(OrbisNgs2MasteringVoiceSetupParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        const auto result = runtime.mastering.Setup(
            ParamAs<OrbisNgs2MasteringVoiceSetupParam>(header).numInputChannels);
        if (result >= 0) {
            state |= StateFlagInUse;
        }
        return result;
    }
    case VoiceParamId::MasteringOutput: {
        if (rack.config.id != RackId::Mastering) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
        }
        if (!sizeIs(sizeof(OrbisNgs2MasteringVoiceOutputParam))) {
            return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_SIZE;
        }
        runtime.mastering.outputId = ParamAs<OrbisNgs2MasteringVoiceOutputParam>(header).outputId;
        return ORBIS_OK;
    }
    default: {
        const u32 family = param_id & 0xF0000000;
        if (rack.config.customId) {
            LOG_WARNING(Lib_Ngs2, "Unimplemented custom voice param id {:#x}", header.id);
            return ORBIS_OK;
        }
        if ((family == 0x10000000 && rack.config.id == RackId::Sampler) ||
            (family == 0x20000000 &&
             (rack.config.id == RackId::Submixer || rack.config.id == RackId::Reverb)) ||
            (family == 0x30000000 && rack.config.id == RackId::Mastering)) {
            LOG_WARNING(Lib_Ngs2, "Unimplemented voice param id {:#x}", header.id);
            return ORBIS_OK;
        }
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ID;
    }
    }
}

/// Every few seconds, writes how far sound gets through the render graph.
void ReportRender(std::span<const std::shared_ptr<Rack>> samplerRacks,
                  std::span<const std::shared_ptr<Rack>> effectRacks,
                  std::span<const std::shared_ptr<Rack>> masteringRacks,
                  std::span<const std::vector<float>> output) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next{};
    static u32 reports = 0;
    static float peak = 0.0f;
    static u32 most_playing = 0;
    static u32 most_routed = 0;

    u32 setup = 0;
    u32 playing = 0;
    u32 routed = 0;
    for (const auto& rack : samplerRacks) {
        for (const auto& runtime : rack->runtime) {
            setup += runtime.sampler.IsSetup();
            if (!runtime.sampler.IsSetup() || !runtime.sampler.playing) {
                continue;
            }
            ++playing;
            routed += std::ranges::any_of(
                runtime.ports, [](const VoicePort& port) { return port.destHandle != 0; });
        }
    }
    most_playing = std::max(most_playing, playing);
    most_routed = std::max(most_routed, routed);
    for (const auto& samples : output) {
        for (const float sample : samples) {
            peak = std::max(peak, std::abs(sample));
        }
    }

    const auto now = Clock::now();
    if (now < next || reports >= 60) {
        return;
    }
    next = now + std::chrono::seconds(5);
    ++reports;
    const auto buses = [](std::span<const std::shared_ptr<Rack>> racks) {
        u32 count = 0;
        for (const auto& rack : racks) {
            for (const auto& runtime : rack->runtime) {
                count += runtime.mastering.IsSetup() && runtime.mastering.playing;
            }
        }
        return count;
    };
    LOG_INFO(Lib_Ngs2,
             "Render: samplers set up {}, most playing {}, of those routed {}, effect buses {}, "
             "mastering {}, output peak {:.4f}",
             setup, most_playing, most_routed, buses(effectRacks), buses(masteringRacks), peak);
    for (const auto& rack : samplerRacks) {
        for (const auto& runtime : rack->runtime) {
            const auto& sampler = runtime.sampler;
            if (sampler.IsSetup() && sampler.playing) {
                LOG_INFO(Lib_Ngs2, "Render: playing voice decoded {} samples, {} blocks queued",
                         sampler.NumDecodedSamples(), sampler.NumQueuedBlocks());
            }
        }
    }
    peak = 0.0f;
    most_playing = 0;
    most_routed = 0;
}

void RenderSystem(System& system, std::span<const OrbisNgs2RenderBufferInfo> buffers, u32 grain) {
    std::vector<std::shared_ptr<Rack>> samplerRacks;
    std::vector<std::shared_ptr<Rack>> effectRacks;
    std::vector<std::shared_ptr<Rack>> masteringRacks;
    for (const auto handle : system.racks) {
        const auto entry = FindHandle(handle, HandleType::Rack);
        if (!entry.rack || !entry.rack->alive) {
            continue;
        }
        if (entry.rack->config.id == RackId::Sampler) {
            samplerRacks.push_back(entry.rack);
        } else if (entry.rack->config.id == RackId::Submixer ||
                   entry.rack->config.id == RackId::Reverb) {
            effectRacks.push_back(entry.rack);
        } else if (entry.rack->config.id == RackId::Mastering) {
            masteringRacks.push_back(entry.rack);
        }
    }

    for (const auto& rack : effectRacks) {
        for (auto& runtime : rack->runtime) {
            if (runtime.mastering.IsSetup()) {
                runtime.mastering.BeginGrain(grain);
            }
        }
    }

    for (const auto& rack : masteringRacks) {
        for (auto& runtime : rack->runtime) {
            if (runtime.mastering.IsSetup()) {
                runtime.mastering.BeginGrain(grain);
            }
        }
    }

    const auto mixToPorts = [grain](const VoiceRuntime& srcRuntime, std::span<const float> samples,
                                    u32 srcChannels, auto&& acceptDest) {
        for (const auto& port : srcRuntime.ports) {
            if (!port.destHandle) {
                continue;
            }
            const auto dest = FindHandle(port.destHandle, HandleType::Voice);
            if (!dest.rack || !acceptDest(dest)) {
                continue;
            }
            auto& target = dest.rack->runtime[dest.voiceIndex].mastering;
            if (!target.IsSetup()) {
                continue;
            }

            std::span<const float> matrix;
            if (port.matrixId >= 0 &&
                static_cast<size_t>(port.matrixId) < srcRuntime.matrices.size()) {
                matrix = srcRuntime.matrices[port.matrixId];
            }
            target.Mix(samples, srcChannels, grain, port.volume, matrix);
        }
    };

    std::vector<float> voiceOutput;
    for (const auto& rack : samplerRacks) {
        for (auto& runtime : rack->runtime) {
            auto& sampler = runtime.sampler;
            if (!sampler.IsSetup() || !sampler.playing || sampler.paused) {
                continue;
            }

            const u32 channels = sampler.NumChannels();
            voiceOutput.resize(static_cast<size_t>(grain) * channels);
            sampler.Render(voiceOutput, grain, system.info->sampleRate);

            mixToPorts(runtime, voiceOutput, channels, [](const HandleEntry& dest) {
                const auto id = dest.rack->config.id;
                return id == RackId::Mastering || id == RackId::Submixer || id == RackId::Reverb;
            });
        }
    }

    for (const auto& rack : effectRacks) {
        for (u32 voiceIdx = 0; voiceIdx < rack->runtime.size(); ++voiceIdx) {
            const auto& runtime = rack->runtime[voiceIdx];
            if (!runtime.mastering.IsSetup() || !runtime.mastering.playing) {
                continue;
            }
            mixToPorts(runtime, runtime.mastering.Input(), runtime.mastering.NumInputChannels(),
                       [&](const HandleEntry& dest) {
                           const auto id = dest.rack->config.id;
                           return (id == RackId::Submixer || id == RackId::Reverb) &&
                                  (dest.rack.get() != rack.get() || dest.voiceIndex != voiceIdx);
                       });
        }
    }

    for (const auto& rack : effectRacks) {
        for (const auto& runtime : rack->runtime) {
            if (!runtime.mastering.IsSetup() || !runtime.mastering.playing) {
                continue;
            }
            mixToPorts(
                runtime, runtime.mastering.Input(), runtime.mastering.NumInputChannels(),
                [](const HandleEntry& dest) { return dest.rack->config.id == RackId::Mastering; });
        }
    }

    std::vector<std::vector<float>> output(buffers.size());
    std::vector<bool> written(buffers.size(), false);
    for (const auto& rack : masteringRacks) {
        for (auto& runtime : rack->runtime) {
            auto& mastering = runtime.mastering;
            if (!mastering.IsSetup() || !mastering.playing || buffers.empty()) {
                continue;
            }
            const u32 bufIdx = mastering.outputId;
            if (bufIdx >= buffers.size()) {
                continue;
            }
            auto& out = output[bufIdx];
            if (out.empty()) {
                out.assign(static_cast<size_t>(grain) * buffers[bufIdx].numChannels, 0.0f);
            }
            mastering.Output(out, buffers[bufIdx].numChannels, grain);
            written[bufIdx] = true;
        }
    }

    ReportRender(samplerRacks, effectRacks, masteringRacks, output);

    for (size_t i = 0; i < buffers.size(); ++i) {
        if (written[i]) {
            ConvertRenderOutput(output[i], buffers[i].buffer, buffers[i].waveformType,
                                static_cast<u32>(output[i].size()));
        }
    }
}

} // namespace

s32 SystemQueryBufferSize(const OrbisNgs2SystemOption* option,
                          OrbisNgs2ContextBufferInfo* outBufferInfo) {
    if (!outBufferInfo) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    OrbisNgs2SystemOption normalized;
    const auto result = ReadSystemOption(option, normalized);
    if (result >= 0) {
        QueryBuffer(*outBufferInfo, SystemBufferSize(normalized));
    }

    return result;
}

s32 SystemCreate(const OrbisNgs2SystemOption* option, const OrbisNgs2ContextBufferInfo* bufferInfo,
                 OrbisNgs2Handle* outHandle) {
    if (!bufferInfo) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
    }

    if (!outHandle) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    OrbisNgs2SystemOption normalized;
    const auto result = ReadSystemOption(option, normalized);
    return result < 0 ? result : CreateSystem(normalized, *bufferInfo, nullptr, outHandle);
}

s32 SystemCreateWithAllocator(const OrbisNgs2SystemOption* option,
                              const OrbisNgs2BufferAllocator* allocator,
                              OrbisNgs2Handle* outHandle) {
    if (!allocator || !allocator->allocHandler) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_ALLOCATOR;
    }

    if (!outHandle) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    const auto callbacks = *allocator;
    OrbisNgs2SystemOption normalized;
    auto result = ReadSystemOption(option, normalized);
    if (result < 0) {
        return result;
    }

    OrbisNgs2ContextBufferInfo buffer{};
    QueryBuffer(buffer, SystemBufferSize(normalized));
    buffer.userData = callbacks.userData;
    result = callbacks.allocHandler(&buffer);
    if (result < 0) {
        return result;
    }

    result = ReadSystemOption(option, normalized);
    if (result >= 0) {
        result = CreateSystem(normalized, buffer, callbacks.freeHandler, outHandle);
    }

    if (result < 0 && callbacks.freeHandler) {
        callbacks.freeHandler(&buffer);
    }

    return result;
}

s32 SystemDestroy(OrbisNgs2Handle systemHandle, OrbisNgs2ContextBufferInfo* outBufferInfo) {
    auto object = LockedHandle{systemHandle, HandleType::System};
    if (!object) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    auto system = object.entry.system;

    // Firmware detaches racks here but their handles and buffers survive until
    // RackDestroy.
    for (const auto rackHandle : system->racks) {
        auto entry = FindHandle(rackHandle, HandleType::Rack);
        entry.rack->info->ownerSystemHandle = 0;
    }

    system->racks.clear();
    system->info->rackCount = 0;
    system->alive = false;

    {
        std::scoped_lock lock{registryMutex};
        handles.erase(systemHandle);
    }

    ReleasedBuffer released{system->buffer, system->freeHandler};
    object.lock.unlock();
    released.Release(outBufferInfo);
    return ORBIS_OK;
}

namespace {
void LogRejectedRack(u32 rackId, const OrbisNgs2RackOption* option, s32 error) {
    if (!option || option->size < sizeof(*option)) {
        LOG_WARNING(Lib_Ngs2, "Rack {:#x} rejected with {:#x}", rackId, static_cast<u32>(error));
        return;
    }
    LOG_WARNING(Lib_Ngs2,
                "Rack {:#x} rejected with {:#x}: size {:#x}, flags {:#x}, grain {}, voices {}, "
                "delay {}, matrices {}, ports {}",
                rackId, static_cast<u32>(error), option->size, option->flags,
                option->maxGrainSamples, option->maxVoices, option->maxInputDelayBlocks,
                option->maxMatrices, option->maxPorts);
}
} // namespace

s32 RackQueryBufferSize(u32 rackId, const OrbisNgs2RackOption* option,
                        OrbisNgs2ContextBufferInfo* outBufferInfo) {
    RackConfig config;
    const auto result = ReadRackOption(rackId, option, config);
    if (result < 0) {
        LogRejectedRack(rackId, option, result);
        return result;
    }

    if (!outBufferInfo) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    QueryBuffer(*outBufferInfo, RackBufferSize(config));
    return ORBIS_OK;
}

s32 RackCreate(OrbisNgs2Handle systemHandle, u32 rackId, const OrbisNgs2RackOption* option,
               const OrbisNgs2ContextBufferInfo* bufferInfo, OrbisNgs2Handle* outHandle) {
    LOG_INFO(Lib_Ngs2, "rack id = {:#x}", rackId);
    RackConfig config;
    auto result = ReadRackOption(rackId, option, config);
    if (result < 0) {
        LogRejectedRack(rackId, option, result);
        return result;
    }

    if (!bufferInfo) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_INFO;
    }

    if (!outHandle) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    return CreateRack(system.entry.system, config, *bufferInfo, nullptr, outHandle);
}

s32 RackCreateWithAllocator(OrbisNgs2Handle systemHandle, u32 rackId,
                            const OrbisNgs2RackOption* option,
                            const OrbisNgs2BufferAllocator* allocator, OrbisNgs2Handle* outHandle) {
    RackConfig config;
    auto result = ReadRackOption(rackId, option, config);
    if (result < 0) {
        return result;
    }

    if (!allocator || !allocator->allocHandler) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_ALLOCATOR;
    }

    if (!outHandle) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    const auto callbacks = *allocator;
    OrbisNgs2ContextBufferInfo buffer{};
    QueryBuffer(buffer, RackBufferSize(config));
    buffer.userData = callbacks.userData;
    result = callbacks.allocHandler(&buffer);
    if (result < 0) {
        return result;
    }

    result = ReadRackOption(rackId, option, config);
    if (result >= 0) {
        auto system = LockedHandle{systemHandle, HandleType::System};
        result = system ? CreateRack(system.entry.system, config, buffer, callbacks.freeHandler,
                                     outHandle)
                        : ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    if (result < 0 && callbacks.freeHandler) {
        callbacks.freeHandler(&buffer);
    }

    return result;
}

s32 RackDestroy(OrbisNgs2Handle rackHandle, OrbisNgs2ContextBufferInfo* outBufferInfo) {
    auto rack = LockedHandle{rackHandle, HandleType::Rack};
    if (!rack) {
        return ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
    }

    auto released = RemoveRack(rack.entry.rack);
    rack.lock.unlock();
    released.Release(outBufferInfo);
    return ORBIS_OK;
}

s32 RackGetVoiceHandle(OrbisNgs2Handle rackHandle, u32 voiceIndex, OrbisNgs2Handle* outHandle) {
    if (!outHandle) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto rack = LockedHandle{rackHandle, HandleType::Rack};
    if (!rack) {
        *outHandle = 0;
        return ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
    }

    if (voiceIndex >= rack.entry.rack->config.option.maxVoices) {
        *outHandle = 0;
        return ORBIS_NGS2_ERROR_INVALID_VOICE_INDEX;
    }

    *outHandle = rack.entry.rack->voices[voiceIndex].handle;
    return ORBIS_OK;
}

s32 SystemEnumHandles(OrbisNgs2Handle* aOutHandle, u32 maxHandles) {
    if (!aOutHandle && maxHandles) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    std::scoped_lock lock{registryMutex};
    u32 count{};
    for (const auto& [handle, entry] : handles) {
        if (entry.type == HandleType::System) {
            if (count < maxHandles) {
                aOutHandle[count] = handle;
            }

            ++count;
        }
    }

    return count;
}

s32 SystemEnumRackHandles(OrbisNgs2Handle systemHandle, OrbisNgs2Handle* aOutHandle,
                          u32 maxHandles) {
    if (!aOutHandle && maxHandles) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    const auto& racks = system.entry.system->racks;
    if (maxHandles) {
        std::copy_n(racks.begin(), std::min<size_t>(racks.size(), maxHandles), aOutHandle);
    }

    return static_cast<s32>(racks.size());
}

s32 SystemGetInfo(OrbisNgs2Handle systemHandle, OrbisNgs2SystemInfo* outInfo, size_t infoSize) {
    if (!outInfo) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    if (infoSize < sizeof(*outInfo)) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_SIZE;
    }

    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    *outInfo = *system.entry.system->info;
    return ORBIS_OK;
}

s32 RackGetInfo(OrbisNgs2Handle rackHandle, OrbisNgs2RackInfo* outInfo, size_t infoSize) {
    if (!outInfo) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    if (infoSize < sizeof(*outInfo)) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_SIZE;
    }

    auto rack = LockedHandle{rackHandle, HandleType::Rack};
    if (!rack) {
        return ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
    }

    const auto& context = *rack.entry.rack;
    std::array<u8, sizeof(OrbisNgs2SamplerRackInfo)> info{};
    std::memcpy(info.data(), context.info, sizeof(*outInfo));

    auto extra = context.config.extra;
    size_t extraCount{};
    switch (context.config.id) {
    case RackId::Sampler:
        extra[0] = context.config.maxChannelWorks;
        extra[1] = extra[7] ? extra[1] : 0;
        extra[6] = extra[5] ? extra[6] : 0;
        extraCount = 8;
        break;
    case RackId::Submixer:
        extraCount = 4;
        break;
    case RackId::Reverb:
        extraCount = 2;
        break;
    case RackId::Mastering:
        extra[1] = 0;
        extraCount = 2;
        break;
    default:
        break;
    }

    std::memcpy(info.data() + sizeof(*outInfo), extra.data(), extraCount * sizeof(u32));
    std::memcpy(outInfo, info.data(),
                std::min(infoSize, sizeof(*outInfo) + extraCount * sizeof(u32)));
    return ORBIS_OK;
}

s32 SystemGetUserData(OrbisNgs2Handle systemHandle, uintptr_t* outUserData) {
    if (!outUserData) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto system = LockedHandle{systemHandle, HandleType::System};
    *outUserData = system ? system.entry.system->userData : 0;
    return system ? ORBIS_OK : ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
}

s32 RackGetUserData(OrbisNgs2Handle rackHandle, uintptr_t* outUserData) {
    if (!outUserData) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto rack = LockedHandle{rackHandle, HandleType::Rack};
    *outUserData = rack ? rack.entry.rack->userData : 0;
    return rack ? ORBIS_OK : ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
}

s32 SystemSetUserData(OrbisNgs2Handle systemHandle, uintptr_t userData) {
    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    system.entry.system->userData = userData;
    return ORBIS_OK;
}

s32 RackSetUserData(OrbisNgs2Handle rackHandle, uintptr_t userData) {
    auto rack = LockedHandle{rackHandle, HandleType::Rack};
    if (!rack) {
        return ORBIS_NGS2_ERROR_INVALID_RACK_HANDLE;
    }

    rack.entry.rack->userData = userData;
    return ORBIS_OK;
}

s32 SystemSetGrainSamples(OrbisNgs2Handle systemHandle, u32 numSamples) {
    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    if (!ValidGrain(numSamples) || numSamples > system.entry.system->info->maxGrainSamples) {
        return ORBIS_NGS2_ERROR_INVALID_NUM_GRAIN_SAMPLES;
    }

    system.entry.system->info->numGrainSamples = numSamples;
    return ORBIS_OK;
}

s32 SystemSetSampleRate(OrbisNgs2Handle systemHandle, u32 sampleRate) {
    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    if (!ValidSampleRate(sampleRate)) {
        return ORBIS_NGS2_ERROR_INVALID_SAMPLE_RATE;
    }

    system.entry.system->info->sampleRate = sampleRate;
    return ORBIS_OK;
}

s32 VoiceGetOwner(OrbisNgs2Handle voiceHandle, OrbisNgs2Handle* outRackHandle, u32* outVoiceId) {
    auto voice = LockedHandle{voiceHandle, HandleType::Voice};
    if (!voice) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
    }

    if (outRackHandle) {
        *outRackHandle = voice.entry.rack->handle;
    }

    if (outVoiceId) {
        *outVoiceId = voice.entry.voiceIndex;
    }

    return ORBIS_OK;
}

u32 CurrentStateFlags(const Rack& rack, u32 voiceIndex) {
    u32 flags = rack.voices[voiceIndex].state;
    if (!(flags & StateFlagInUse) || voiceIndex >= rack.runtime.size()) {
        return flags;
    }
    const auto& runtime = rack.runtime[voiceIndex];
    if (rack.config.id != RackId::Sampler) {
        return runtime.mastering.playing ? flags | StateFlagPlaying : flags;
    }
    const auto& sampler = runtime.sampler;
    if (sampler.paused) {
        return flags | StateFlagPlaying | StateFlagPaused;
    }
    if (sampler.playing && !sampler.RanOut()) {
        return flags | StateFlagPlaying;
    }
    return sampler.NumDecodedSamples() > 0 ? flags | StateFlagStopped : flags;
}

s32 VoiceGetStateFlags(OrbisNgs2Handle voiceHandle, u32* outStateFlags) {
    if (!outStateFlags) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    auto voice = LockedHandle{voiceHandle, HandleType::Voice};
    *outStateFlags = voice ? CurrentStateFlags(*voice.entry.rack, voice.entry.voiceIndex) : 0;
    return voice ? ORBIS_OK : ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
}

s32 VoiceGetState(OrbisNgs2Handle voiceHandle, OrbisNgs2VoiceState* outState, size_t stateSize) {
    if (!outState) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS;
    }

    if (stateSize < sizeof(*outState)) {
        return ORBIS_NGS2_ERROR_INVALID_OUT_SIZE;
    }

    auto voice = LockedHandle{voiceHandle, HandleType::Voice};
    if (!voice) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
    }

    const auto id = voice.entry.rack->config.id;
    const size_t fullSize = id == RackId::Sampler    ? sizeof(OrbisNgs2SamplerVoiceState)
                            : id == RackId::Submixer ? sizeof(OrbisNgs2SubmixerVoiceState)
                            : id == RackId::Reverb   ? sizeof(OrbisNgs2ReverbVoiceState)
                                                     : sizeof(OrbisNgs2MasteringVoiceState);

    // Firmware accepts intermediate sizes without writing any part of the state.
    if (stateSize == sizeof(*outState) || stateSize >= fullSize) {
        std::memset(outState, 0, stateSize == sizeof(*outState) ? sizeof(*outState) : fullSize);
        outState->stateFlags = CurrentStateFlags(*voice.entry.rack, voice.entry.voiceIndex);
        if (id == RackId::Sampler && stateSize >= fullSize) {
            const auto& sampler = voice.entry.rack->runtime[voice.entry.voiceIndex].sampler;
            if (voice.entry.rack->config.customId) {
                auto* samplerState = reinterpret_cast<OrbisNgs2CustomSamplerVoiceState*>(outState);
                samplerState->waveformData = sampler.WaveformData();
                samplerState->numDecodedSamples = sampler.NumDecodedSamples();
                samplerState->decodedDataSize = sampler.DecodedDataSize();
                samplerState->userData = sampler.UserData();
                samplerState->numQueuedBlocks = sampler.NumQueuedBlocks();
            } else {
                auto* samplerState = reinterpret_cast<OrbisNgs2SamplerVoiceState*>(outState);
                samplerState->numDecodedSamples = sampler.NumDecodedSamples();
                samplerState->decodedDataSize = sampler.DecodedDataSize();
                samplerState->userData = sampler.UserData();
                samplerState->waveformData = sampler.WaveformData();
            }
        }
    }

    return ORBIS_OK;
}

s32 SystemRender(OrbisNgs2Handle systemHandle, const OrbisNgs2RenderBufferInfo* aBufferInfo,
                 u32 numBufferInfo) {
    auto system = LockedHandle{systemHandle, HandleType::System};
    if (!system) {
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }

    if (numBufferInfo > 16 || !numBufferInfo || !aBufferInfo) {
        return ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
    }

    const auto buffers = std::span{aBufferInfo, numBufferInfo};
    const size_t grain = system.entry.system->info->numGrainSamples;
    s32 result = ORBIS_OK;

    for (const auto& buffer : buffers) {
        if (buffer.numChannels != 1 && buffer.numChannels != 2 && buffer.numChannels != 6 &&
            buffer.numChannels != 8) {
            result = ORBIS_NGS2_ERROR_INVALID_NUM_CHANNELS;
            break;
        }

        const auto type = static_cast<RenderWaveformType>(buffer.waveformType);
        if (type != RenderWaveformType::PcmI16LittleEndian &&
            type != RenderWaveformType::PcmI16BigEndian &&
            type != RenderWaveformType::PcmF32LittleEndian &&
            type != RenderWaveformType::PcmF32BigEndian) {
            result = ORBIS_NGS2_ERROR_INVALID_WAVEFORM_TYPE;
            break;
        }

        if (!buffer.buffer) {
            result = ORBIS_NGS2_ERROR_INVALID_BUFFER_ADDRESS;
            break;
        }

        const size_t bytes = type == RenderWaveformType::PcmI16LittleEndian ||
                                     type == RenderWaveformType::PcmI16BigEndian
                                 ? 2
                                 : 4;
        const size_t required = bytes * buffer.numChannels * grain;
        if (buffer.bufferSize < required) {
            result = ORBIS_NGS2_ERROR_INVALID_BUFFER_SIZE;
            break;
        }
    }

    for (const auto& buffer : buffers) {
        if (buffer.buffer) {
            const auto type = static_cast<RenderWaveformType>(buffer.waveformType);
            const size_t bytes = type == RenderWaveformType::PcmI16LittleEndian ||
                                         type == RenderWaveformType::PcmI16BigEndian
                                     ? 2
                                     : 4;
            std::memset(buffer.buffer, 0,
                        result < 0 ? buffer.bufferSize : bytes * buffer.numChannels * grain);
        }
    }

    if (result >= 0) {
        RenderSystem(*system.entry.system, buffers, static_cast<u32>(grain));
        ++system.entry.system->info->renderCount;
    }

    return result;
}

s32 VoiceControl(OrbisNgs2Handle voiceHandle, const OrbisNgs2VoiceParamHeader* paramList) {
    if (!paramList) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_CONTROL_ADDRESS;
    }

    auto voice = LockedHandle{voiceHandle, HandleType::Voice};
    if (!voice) {
        return ORBIS_NGS2_ERROR_INVALID_VOICE_HANDLE;
    }

    if (voice.entry.rack->runtime.empty()) {
        LOG_DEBUG(Lib_Ngs2, "Voice control on unsupported rack id {:#x}",
                  static_cast<u32>(voice.entry.rack->config.id));
        return ORBIS_OK;
    }

    constexpr u32 MaxParams = 4096;
    u32 count = 0;
    s32 first_error = ORBIS_OK;
    for (const auto* header = paramList; header; header = NextParam(header)) {
        if (++count > MaxParams) {
            return ORBIS_NGS2_ERROR_DETECTED_CIRCULAR_VOICE_CONTROL;
        }
        const auto result = ApplyVoiceParam(voice.entry, *header);
        if (result < 0) {
            static u32 logged = 0;
            if (logged < 30) {
                ++logged;
                LOG_WARNING(Lib_Ngs2, "Voice param {:#x} on rack {:#x} failed with {:#x}",
                            header->id, static_cast<u32>(voice.entry.rack->config.id),
                            static_cast<u32>(result));
            }
            // Apply what follows as well, so that one unknown parameter does not drop a Play.
            if (first_error == ORBIS_OK) {
                first_error = result;
            }
        }
    }

    return first_error;
}

} // namespace Libraries::Ngs2::Impl
