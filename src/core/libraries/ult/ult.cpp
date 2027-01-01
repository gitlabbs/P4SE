// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

// libSceUlt queues: fixed-size messages passed between threads. Only the queue part of the
// library is implemented; user level threads, mutexes and semaphores are not yet.

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/libs.h"
#include "core/libraries/ult/ult.h"

namespace Libraries::Ult {

namespace {

constexpr s32 ErrorNull = 0x80810001;
constexpr s32 ErrorRange = 0x80810003;
constexpr s32 ErrorInvalid = 0x80810004;
constexpr s32 ErrorState = 0x80810006;
constexpr s32 ErrorAgain = 0x80810008;

constexpr u64 MaxDataSize = 1 << 20;
constexpr u32 DefaultCapacity = 64;

struct DataPool {
    u32 num_data;
    u64 data_size;
};

struct Queue {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::vector<u8>> items;
    u64 data_size{};
    u32 capacity{};
    bool destroyed{};
};

// The guest objects are opaque to the game, so their state is kept here, keyed by address.
std::mutex g_mutex;
std::map<const void*, DataPool> g_data_pools;
std::map<const void*, std::shared_ptr<Queue>> g_queues;

std::shared_ptr<Queue> FindQueue(const void* queue) {
    std::scoped_lock lock{g_mutex};
    const auto it = g_queues.find(queue);
    return it == g_queues.end() ? nullptr : it->second;
}

s32 PS4_SYSV_ABI sceUltInitialize() {
    LOG_INFO(Lib_Ult, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUltFinalize() {
    LOG_INFO(Lib_Ult, "called");
    return ORBIS_OK;
}

// Option blocks are only ever passed back to this library, which ignores them.
s32 PS4_SYSV_ABI OptParamInitialize() {
    return ORBIS_OK;
}

u64 PS4_SYSV_ABI sceUltWaitingQueueResourcePoolGetWorkAreaSize(u32 num_threads,
                                                               u32 num_sync_objects) {
    return (u64{num_threads} + num_sync_objects + 1) * 64;
}

s32 PS4_SYSV_ABI sceUltWaitingQueueResourcePoolCreate(void* pool, const char* name, u32 num_threads,
                                                      u32 num_sync_objects, void* work_area,
                                                      const void* opt_param, u32 build_version) {
    LOG_INFO(Lib_Ult, "name = {}, threads = {}, objects = {}", name ? name : "", num_threads,
             num_sync_objects);
    return pool ? ORBIS_OK : ErrorNull;
}

s32 PS4_SYSV_ABI sceUltWaitingQueueResourcePoolDestroy(void* pool) {
    return pool ? ORBIS_OK : ErrorNull;
}

u64 PS4_SYSV_ABI sceUltQueueDataResourcePoolGetWorkAreaSize(u32 num_data, u64 data_size,
                                                            u32 num_queue_objects) {
    return u64{num_data} * ((data_size + 7) & ~u64{7}) + (u64{num_queue_objects} + 1) * 64;
}

s32 PS4_SYSV_ABI sceUltQueueDataResourcePoolCreate(void* pool, const char* name, u32 num_data,
                                                   u64 data_size, u32 num_queue_objects,
                                                   void* waiting_pool, void* work_area,
                                                   const void* opt_param, u32 build_version) {
    LOG_INFO(Lib_Ult, "name = {}, data = {} x {} bytes", name ? name : "", num_data, data_size);
    if (!pool) {
        return ErrorNull;
    }
    std::scoped_lock lock{g_mutex};
    g_data_pools[pool] = {num_data, data_size};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUltQueueDataResourcePoolDestroy(void* pool) {
    std::scoped_lock lock{g_mutex};
    return g_data_pools.erase(pool) ? ORBIS_OK : ErrorState;
}

s32 PS4_SYSV_ABI sceUltQueueCreate(void* queue, const char* name, u64 data_size, void* waiting_pool,
                                   void* data_pool, const void* opt_param, u32 build_version) {
    LOG_INFO(Lib_Ult, "name = {}, data size = {}", name ? name : "", data_size);
    if (!queue) {
        return ErrorNull;
    }
    if (data_size == 0 || data_size > MaxDataSize) {
        LOG_ERROR(Lib_Ult, "unexpected data size {}", data_size);
        return ErrorRange;
    }
    auto state = std::make_shared<Queue>();
    state->data_size = data_size;
    std::scoped_lock lock{g_mutex};
    const auto pool = g_data_pools.find(data_pool);
    state->capacity = pool == g_data_pools.end() ? DefaultCapacity
                                                 : std::max<u32>(pool->second.num_data, 1);
    g_queues[queue] = std::move(state);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUltQueueDestroy(void* queue) {
    std::shared_ptr<Queue> state;
    {
        std::scoped_lock lock{g_mutex};
        const auto it = g_queues.find(queue);
        if (it == g_queues.end()) {
            return ErrorState;
        }
        state = it->second;
        g_queues.erase(it);
    }
    std::scoped_lock lock{state->mutex};
    state->destroyed = true;
    state->changed.notify_all();
    return ORBIS_OK;
}

s32 Push(void* queue, const void* data, bool wait) {
    if (!queue || !data) {
        return ErrorNull;
    }
    const auto state = FindQueue(queue);
    if (!state) {
        return ErrorInvalid;
    }
    std::unique_lock lock{state->mutex};
    const auto has_room = [&] { return state->destroyed || state->items.size() < state->capacity; };
    if (!has_room()) {
        if (!wait) {
            return ErrorAgain;
        }
        state->changed.wait(lock, has_room);
    }
    if (state->destroyed) {
        return ErrorState;
    }
    const auto* bytes = static_cast<const u8*>(data);
    state->items.emplace_back(bytes, bytes + state->data_size);
    state->changed.notify_all();
    return ORBIS_OK;
}

s32 Pop(void* queue, void* data, bool wait) {
    if (!queue || !data) {
        return ErrorNull;
    }
    const auto state = FindQueue(queue);
    if (!state) {
        return ErrorInvalid;
    }
    std::unique_lock lock{state->mutex};
    const auto has_item = [&] { return state->destroyed || !state->items.empty(); };
    if (!has_item()) {
        if (!wait) {
            return ErrorAgain;
        }
        state->changed.wait(lock, has_item);
    }
    if (state->items.empty()) {
        return ErrorState;
    }
    std::memcpy(data, state->items.front().data(), state->data_size);
    state->items.pop_front();
    state->changed.notify_all();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUltQueuePush(void* queue, const void* data) {
    return Push(queue, data, true);
}

s32 PS4_SYSV_ABI sceUltQueueTryPush(void* queue, const void* data) {
    return Push(queue, data, false);
}

s32 PS4_SYSV_ABI sceUltQueuePop(void* queue, void* data) {
    return Pop(queue, data, true);
}

s32 PS4_SYSV_ABI sceUltQueueTryPop(void* queue, void* data) {
    return Pop(queue, data, false);
}

} // namespace

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceUlt", 1, "libSceUlt");
    lib.Export<&sceUltInitialize>("hZIg1EWGsHM");
    lib.Export<&sceUltFinalize>("d-kSG2fLrvI");
    lib.Export<&OptParamInitialize>("V2u3WLrwh64"); // UlthreadRuntime
    lib.Export<&OptParamInitialize>("LuLTRt0rfTw"); // WaitingQueueResourcePool
    lib.Export<&OptParamInitialize>("6gYjd50q0CE"); // QueueDataResourcePool
    lib.Export<&OptParamInitialize>("TkASc9I-xX0"); // Queue
    lib.Export<&sceUltWaitingQueueResourcePoolGetWorkAreaSize>("WIWV1Qd7PFU");
    lib.Export<&sceUltWaitingQueueResourcePoolCreate>("YiHujOG9vXY");
    lib.Export<&sceUltWaitingQueueResourcePoolDestroy>("or55417wcDk");
    lib.Export<&sceUltQueueDataResourcePoolGetWorkAreaSize>("evj9YPkS8s4");
    lib.Export<&sceUltQueueDataResourcePoolCreate>("TFHm6-N6vks");
    lib.Export<&sceUltQueueDataResourcePoolDestroy>("dh11uAUWNyM");
    lib.Export<&sceUltQueueCreate>("9Y5keOvb6ok");
    lib.Export<&sceUltQueueDestroy>("PP9nZxpSKLY");
    lib.Export<&sceUltQueuePush>("dUwpX3e5NDE");
    lib.Export<&sceUltQueueTryPush>("6Mc2Xs7pI1I");
    lib.Export<&sceUltQueuePop>("RVSq2tsm2yw");
    lib.Export<&sceUltQueueTryPop>("uZz3ci7XYqc");
}

} // namespace Libraries::Ult
