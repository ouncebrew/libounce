/* SPDX-License-Identifier: ISC
 * Original libounce Switch 2 VIC (`vic:u`) and syncpoint (`syncpt:s`) wrapper.
 * Copyright (c) 2026 libounce contributors.
 *
 * Pure-TIPC wire layouts verified against Switch 2 FW 23.0.1 `0400000000000063`
 * (`0xc6270`, `0xc68c0`, `0xc7e80`, `0xc8be0`, `0xc8fd0`, `0xbafa0`, `0xbb450`,
 * `0xbcca0`) and `0400000000000070` (`0x43aa0`, `0x7ed50`).
 */
#include <string.h>
#include "switch2/services/vic.h"
#include "switch/arm/counter.h"
#include "switch/kernel/mutex.h"
#include "switch/kernel/svc.h"
#include "switch/services/sm.h"

_Static_assert(sizeof(VicLayer) == 0x28, "VicLayer wire size");
_Static_assert(sizeof(VicJob) == 0xB8, "VicJob wire size");
_Static_assert(offsetof(VicJob, layers) == 0x04, "VicJob layers offset");
_Static_assert(offsetof(VicJob, dst_width) == 0xA4, "VicJob dst_width offset");
_Static_assert(offsetof(VicJob, dst_format) == 0xA8, "VicJob dst_format offset");
_Static_assert(offsetof(VicJob, dst_handle) == 0xAC, "VicJob dst_handle offset");
_Static_assert(offsetof(VicJob, dst_offset) == 0xB0, "VicJob dst_offset offset");
_Static_assert(sizeof(VicFence) == 0x10, "VicFence wire size");

static bool _vicFormatValid(u32 fmt) {
    return (fmt == VicPixelFormat_Y8Pitch) ||
           (fmt >= VicPixelFormat_YuyvPitch && fmt <= VicPixelFormat_A8Pitch);
}

static bool _vicDimValid(u16 d) {
    return d >= 16u && d <= 16384u;
}

static bool _vicDimsValidForFormat(u16 w, u16 h, u32 fmt) {
    if (!_vicDimValid(w) || !_vicDimValid(h) || !_vicFormatValid(fmt))
        return false;
    // 0063:0x213b00 / 0x214550 trap udf #0x8006 on odd subsampled dimensions.
    if (fmt == VicPixelFormat_YuyvPitch || fmt == VicPixelFormat_YuyvBlockLinear)
        return (w & 1u) == 0u;
    if (fmt == VicPixelFormat_Nv12Pitch || fmt == VicPixelFormat_Nv12BlockLinear)
        return ((w | h) & 1u) == 0u;
    return true;
}

static u64 _vicAlignUpU64(u64 v, u64 align) {
    return (v + (align - 1ULL)) & ~(align - 1ULL);
}

// Computes exact minimum byte size and base alignment matching 0063:0xc7e80 / 0x2138f0 / 0x213b00 / 0x214550.
static bool _vicSurfaceLayoutInfo(u16 w, u16 h, u32 fmt, u64* out_min_bytes, u32* out_align) {
    if (!_vicDimsValidForFormat(w, h, fmt))
        return false;

    u64 bytes = 0;
    u32 align = 0x400u;
    switch (fmt) {
        case VicPixelFormat_Y8Pitch:
        case VicPixelFormat_A8Pitch: {
            const u64 pitch = _vicAlignUpU64((u64)w, 256ULL);
            const u64 ah    = _vicAlignUpU64((u64)h, 4ULL);
            bytes = pitch * ah;
            align = 0x400u;
            break;
        }
        case VicPixelFormat_YuyvPitch: {
            const u64 pitch = _vicAlignUpU64((u64)w * 2ULL, 256ULL);
            const u64 ah    = _vicAlignUpU64((u64)h, 4ULL);
            bytes = pitch * ah;
            align = 0x400u;
            break;
        }
        case VicPixelFormat_YuyvBlockLinear: {
            const u64 pitch = _vicAlignUpU64((u64)w * 2ULL, 64ULL);
            const u64 ah    = _vicAlignUpU64((u64)h, 128ULL);
            bytes = pitch * ah;
            align = 0x2000u;
            break;
        }
        case VicPixelFormat_Nv12Pitch: {
            const u64 pitch = _vicAlignUpU64((u64)w, 256ULL);
            const u64 p0    = pitch * _vicAlignUpU64((u64)h, 4ULL);
            const u64 off1  = _vicAlignUpU64(p0, 0x400ULL);
            const u64 p1    = pitch * _vicAlignUpU64((u64)(h >> 1), 4ULL);
            bytes = off1 + p1;
            align = 0x400u;
            break;
        }
        case VicPixelFormat_Nv12BlockLinear: {
            const u64 pitch = _vicAlignUpU64((u64)w, 64ULL);
            const u64 p0    = pitch * _vicAlignUpU64((u64)h, 128ULL);
            const u64 off1  = _vicAlignUpU64(p0, 0x2000ULL);
            const u64 p1    = pitch * _vicAlignUpU64((u64)(h >> 1), 128ULL);
            bytes = off1 + p1;
            align = 0x2000u;
            break;
        }
        case VicPixelFormat_Rgba8888Pitch: {
            const u64 pitch = _vicAlignUpU64((u64)w * 4ULL, 256ULL);
            const u64 ah    = _vicAlignUpU64((u64)h, 4ULL);
            bytes = pitch * ah;
            align = 0x400u;
            break;
        }
        case VicPixelFormat_Rgba8888BlockLinear: {
            const u64 pitch = _vicAlignUpU64((u64)w * 4ULL, 64ULL);
            const u64 ah    = _vicAlignUpU64((u64)h, 128ULL);
            bytes = pitch * ah;
            align = 0x2000u;
            break;
        }
        default:
            return false;
    }

    *out_min_bytes = bytes;
    *out_align     = align;
    return true;
}

static bool _vicCheckTrackedSurface(const VicSession* s, u32 handle, u32 offset,
                                    u16 w, u16 h, u32 fmt) {
    u64 min_bytes = 0;
    u32 align     = 0;
    if (!_vicSurfaceLayoutInfo(w, h, fmt, &min_bytes, &align))
        return false;

    u32 idx = VIC_MAX_TRACKED_BUFFERS;
    for (u32 i = 0; i < s->tracked_count; ++i) {
        if (s->tracked_handles[i] == handle) {
            idx = i;
            break;
        }
    }
    if (idx == VIC_MAX_TRACKED_BUFFERS)
        return false;

    const u64 buf_sz = s->tracked_sizes[idx];
    if ((u64)offset > buf_sz || (buf_sz - (u64)offset) < min_bytes)
        return false;

    if (align == 0x2000u) {
        if ((offset & 0xFFFu) != 0u)
            return false;
        const u32 odd4k = (s->tracked_odd4k_mask >> idx) & 1u;
        if ((((offset >> 12) ^ odd4k) & 1u) != 0u)
            return false;
    } else {
        if ((offset & (align - 1u)) != 0u)
            return false;
    }
    return true;
}

void vicJobInit(VicJob* job, u8 clear_mode,
                u16 dst_width, u16 dst_height, u32 dst_format,
                u32 dst_handle, u32 dst_offset) {
    if (!job) return;
    memset(job, 0, sizeof(*job));
    job->clear_mode = clear_mode;
    for (u32 i = 0; i < VIC_MAX_LAYERS; ++i) {
        job->layers[i].blend_src_c = VicBlendSrcColor_One;
        job->layers[i].blend_dst_c = VicBlendDstColor_Zero;
        job->layers[i].blend_src_a = VicBlendAlpha_One;
        job->layers[i].blend_dst_a = VicBlendAlpha_Zero;
    }
    job->dst_width  = dst_width;
    job->dst_height = dst_height;
    job->dst_format = dst_format;
    job->dst_handle = dst_handle;
    job->dst_offset = dst_offset;
}

void vicLayerSetCopy(VicLayer* layer, u16 width, u16 height,
                     u32 format, u32 handle, u32 offset) {
    if (!layer) return;
    memset(layer, 0, sizeof(*layer));
    layer->flags        = VicLayerFlag_Enable;
    layer->width        = width;
    layer->height       = height;
    layer->format       = format;
    layer->nvmap_handle = handle;
    layer->offset       = offset;
    layer->blend_src_c  = VicBlendSrcColor_One;
    layer->blend_dst_c  = VicBlendDstColor_Zero;
    layer->blend_src_a  = VicBlendAlpha_One;
    layer->blend_dst_a  = VicBlendAlpha_Zero;
}

void vicLayerSetBlend(VicLayer* layer, u16 width, u16 height,
                      u32 format, u32 handle, u32 offset,
                      u16 dst_x, u16 dst_y, u16 dst_w, u16 dst_h,
                      bool premultiplied) {
    if (!layer) return;
    memset(layer, 0, sizeof(*layer));
    layer->flags        = (u8)(VicLayerFlag_Enable | VicLayerFlag_DstRect);
    layer->width        = width;
    layer->height       = height;
    layer->format       = format;
    layer->nvmap_handle = handle;
    layer->offset       = offset;
    layer->dst_x        = dst_x;
    layer->dst_y        = dst_y;
    layer->dst_w        = dst_w;
    layer->dst_h        = dst_h;
    layer->blend_src_c  = premultiplied ? VicBlendSrcColor_One : VicBlendSrcColor_SrcAlpha;
    layer->blend_dst_c  = VicBlendDstColor_InvSrcAlpha;
    layer->blend_src_a  = VicBlendAlpha_One;
    layer->blend_dst_a  = VicBlendAlpha_Alt; // Porter-Duff Source-Over: out.a = As + Ad*(1 - As)
}

void vicLayerSetSrcCrop(VicLayer* layer, u16 src_x, u16 src_y, u16 src_w, u16 src_h) {
    if (!layer) return;
    layer->flags |= VicLayerFlag_SrcCrop;
    layer->src_x  = src_x;
    layer->src_y  = src_y;
    layer->src_w  = src_w;
    layer->src_h  = src_h;
}

bool vicValidateJob(const VicJob* job) {
    if (!job) return false;
    if (job->clear_mode > VicClearMode_Transparent) return false;
    if (!_vicDimsValidForFormat(job->dst_width, job->dst_height, job->dst_format)) return false;
    if (job->dst_handle == 0u) return false;

    for (u32 i = 0; i < VIC_MAX_LAYERS; ++i) {
        const VicLayer* l = &job->layers[i];
        // Valid layer flag combinations: {0, 1, 3, 5, 7} (bitmask 0xAB).
        if (l->flags > 7u || (((0xABu >> l->flags) & 1u) == 0u)) return false;
        // Blend table bounds validated by 0063:0xc8be0 (out-of-range faults 0063).
        if (l->blend_src_c > VicBlendSrcColor_InvDstAlpha ||
            l->blend_dst_c > VicBlendDstColor_InvDstAlpha ||
            l->blend_src_a > VicBlendAlpha_Alt ||
            l->blend_dst_a > VicBlendAlpha_Alt) {
            return false;
        }
        if (l->flags & VicLayerFlag_Enable) {
            if (!_vicDimsValidForFormat(l->width, l->height, l->format)) return false;
            if (l->nvmap_handle == 0u) return false;

            u32 sw = l->width;
            u32 sh = l->height;
            if (l->flags & VicLayerFlag_SrcCrop) {
                if (l->src_w == 0u || l->src_h == 0u) return false;
                if ((u32)l->src_x + (u32)l->src_w > l->width) return false;
                if ((u32)l->src_y + (u32)l->src_h > l->height) return false;
                sw = l->src_w;
                sh = l->src_h;
            }

            u32 dw = job->dst_width;
            u32 dh = job->dst_height;
            if (l->flags & VicLayerFlag_DstRect) {
                if (l->dst_w == 0u || l->dst_h == 0u) return false;
                if ((u32)l->dst_x + (u32)l->dst_w > job->dst_width) return false;
                if ((u32)l->dst_y + (u32)l->dst_h > job->dst_height) return false;
                dw = l->dst_w;
                dh = l->dst_h;
            }

            if (sw > dw * 16u || dw > sw * 16u) return false;
            if (sh > dh * 16u || dh > sh * 16u) return false;
        }
    }
    return true;
}

bool vicFenceIsEmpty(const VicFence* fence) {
    if (!fence) return true;
    return fence->syncpt_id == 0u && fence->is_64bit == 0u && fence->threshold == 0u;
}

bool vicFenceIsReached(const VicFence* fence, u64 current_value, u8 current_is_64bit) {
    if (!fence || vicFenceIsEmpty(fence)) return true;
    if (current_is_64bit == 1u && fence->is_64bit == 1u)
        return current_value >= fence->threshold;
    return (s32)((u32)current_value - (u32)fence->threshold) >= 0;
}

// ---------------------------------------------------------------------------
// Pure-TIPC session openers (smGetServiceOriginal ONLY — never smGetService)
// ---------------------------------------------------------------------------

static Result _vicOpenPortSession(TipcService* out, u32 slot_id) {
    *out = (TipcService){0};

    Handle port_h = INVALID_HANDLE;
    Result rc = smGetServiceOriginal(&port_h, smEncodeName("vic:u"));
    if (R_FAILED(rc)) return rc;

    TipcService port;
    tipcCreate(&port, port_h);

    TipcService sess = {0};
    // vic:u Open: TIPC cmd 1 (wire 0x11), 1 copy handle (CUR_PROCESS_HANDLE), u32 slot_id -> 1 move handle.
    rc = tipcDispatchIn(&port, 1, slot_id,
        .in_num_handles  = 1,
        .in_handles      = { CUR_PROCESS_HANDLE },
        .out_num_objects = 1,
        .out_objects     = &sess,
    );
    tipcClose(&port);

    if (R_SUCCEEDED(rc)) {
        if (sess.session == INVALID_HANDLE)
            return MAKERESULT(Module_Libnx, LibnxError_IoError);
        *out = sess;
    }
    return rc;
}

static Result _vicOpenSyncptSession(TipcService* out, u32 client_id) {
    *out = (TipcService){0};

    Handle port_h = INVALID_HANDLE;
    Result rc = smGetServiceOriginal(&port_h, smEncodeName("syncpt:s"));
    if (R_FAILED(rc)) return rc;

    TipcService port;
    tipcCreate(&port, port_h);

    TipcService sess = {0};
    // syncpt:s Open: TIPC cmd 1 (wire 0x11), u32 client_id -> 1 move handle.
    rc = tipcDispatchIn(&port, 1, client_id,
        .out_num_objects = 1,
        .out_objects     = &sess,
    );
    tipcClose(&port);

    if (R_SUCCEEDED(rc)) {
        if (sess.session == INVALID_HANDLE)
            return MAKERESULT(Module_Libnx, LibnxError_IoError);
        *out = sess;
    }
    return rc;
}

static Result _vicUnregisterRaw(TipcService* vic, u32 handle) {
    // vic:u UnregisterBuffer: TIPC cmd 102 (wire 0x76), u32 nvmap_handle.
    return tipcDispatchIn(vic, 102, handle);
}

static Mutex       s_syncpt_lock = 0;
static TipcService s_cached_syncpt = {0};
static u32         s_cached_syncpt_client_id = 0;

static Result _vicAcquireSyncpt(TipcService* out_syncpt, u32* out_client_id, u32 req_client_id) {
    *out_syncpt    = (TipcService){0};
    *out_client_id = 0;

    mutexLock(&s_syncpt_lock);

    // FW 23.0.1 0063:0xbb450 / 0xbb600 sets a syncpt:s slot's in_use byte via swpab on Open
    // and never clears it on close, permanently consuming that slot until reboot. Reuse the
    // process-cached handle whenever it satisfies req_client_id.
    if (s_cached_syncpt.session != INVALID_HANDLE &&
        (req_client_id == VicSyncptClientId_Auto || req_client_id == s_cached_syncpt_client_id)) {
        *out_syncpt    = s_cached_syncpt;
        *out_client_id = s_cached_syncpt_client_id;
        mutexUnlock(&s_syncpt_lock);
        return 0;
    }

    TipcService sess = {0};
    u32 claimed_id   = 0;
    Result rc        = MAKERESULT(Module_Libnx, LibnxError_NotFound);

    if (req_client_id == VicSyncptClientId_Auto) {
        // Only client IDs 2 and 3 grant GetValue read bits (+0x50..+0x83 = 0xFFFFFFFF) in
        // 0063@0x385288 / 0x385358; 0x71 and 0x82 have zero read masks and fail with 0x100f3.
        static const u32 kCandidates[2] = {
            VicSyncptClientId_Slot0,
            VicSyncptClientId_Slot1,
        };
        for (u32 i = 0; i < 2u; ++i) {
            rc = _vicOpenSyncptSession(&sess, kCandidates[i]);
            if (R_SUCCEEDED(rc)) {
                claimed_id = kCandidates[i];
                break;
            }
        }
    } else {
        rc = _vicOpenSyncptSession(&sess, req_client_id);
        if (R_SUCCEEDED(rc))
            claimed_id = req_client_id;
    }

    if (R_SUCCEEDED(rc)) {
        if (s_cached_syncpt.session == INVALID_HANDLE &&
            (claimed_id == VicSyncptClientId_Slot0 || claimed_id == VicSyncptClientId_Slot1)) {
            s_cached_syncpt           = sess;
            s_cached_syncpt_client_id = claimed_id;
        }
        *out_syncpt    = sess;
        *out_client_id = claimed_id;
    }

    mutexUnlock(&s_syncpt_lock);
    return rc;
}

Result vicOpenWithIds(VicSession* out, u32 vic_slot_id, u32 syncpt_client_id) {
    if (!out) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out, 0, sizeof(*out));

    Result rc = _vicOpenPortSession(&out->vic, vic_slot_id);
    if (R_FAILED(rc)) return rc;

    rc = _vicAcquireSyncpt(&out->syncpt, &out->syncpt_client_id, syncpt_client_id);
    if (R_FAILED(rc)) {
        tipcClose(&out->vic);
        memset(out, 0, sizeof(*out));
        return rc;
    }
    return 0;
}

Result vicOpen(VicSession* out) {
    return vicOpenWithIds(out, VIC_SLOT_DEFAULT, VicSyncptClientId_Auto);
}

void vicClose(VicSession* s) {
    if (!s) return;
    if (s->vic.session != INVALID_HANDLE) {
        // Always unregister tracked buffers in reverse order before closing vic:u.
        while (s->tracked_count > 0u) {
            const u32 idx = s->tracked_count - 1u;
            const u32 handle = s->tracked_handles[idx];
            s->tracked_handles[idx] = 0u;
            s->tracked_count = idx;
            if (handle != 0u)
                (void)_vicUnregisterRaw(&s->vic, handle);
        }
        tipcClose(&s->vic);
    }
    if (s->syncpt.session != INVALID_HANDLE) {
        mutexLock(&s_syncpt_lock);
        const bool is_cached = (s->syncpt.session == s_cached_syncpt.session);
        mutexUnlock(&s_syncpt_lock);
        if (!is_cached)
            tipcClose(&s->syncpt);
    }
    memset(s, 0, sizeof(*s));
}

Result vicGetWidthAlignment(VicSession* s, u32 format, u64* out_alignment) {
    if (!s || s->vic.session == INVALID_HANDLE || !out_alignment || !_vicFormatValid(format))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    u64 align = 0;
    // vic:u GetWidthAlignment: TIPC cmd 2 (wire 0x12), u32 format -> u64 align.
    Result rc = tipcDispatchInOut(&s->vic, 2, format, align);
    if (R_SUCCEEDED(rc)) *out_alignment = align;
    return rc;
}

Result vicGetSurfaceRequirement(VicSession* s, u16 width, u16 height, u32 format,
                                VicSurfaceRequirement* out_req) {
    if (!s || s->vic.session == INVALID_HANDLE || !out_req ||
        !_vicDimsValidForFormat(width, height, format))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    const struct {
        u32 width;
        u32 height;
        u32 format;
    } in = { width, height, format };
    _Static_assert(sizeof(in) == 12, "vicGetSurfaceRequirement input size");

    struct NX_PACKED {
        u64 size;
        u64 alignment;
    } out = { 0, 0 };
    _Static_assert(sizeof(out) == 16, "vicGetSurfaceRequirement output size");

    // vic:u GetSurfaceRequirement: TIPC cmd 1 (wire 0x11), {u32 w, u32 h, u32 fmt} -> {u64 sz, u64 align}.
    Result rc = tipcDispatchInOut(&s->vic, 1, in, out);
    if (R_SUCCEEDED(rc)) {
        out_req->size      = out.size;
        out_req->alignment = out.alignment;
    }
    return rc;
}

Result vicRegisterBuffer(VicSession* s, void* address, size_t size, u32* out_handle) {
    if (!s || s->vic.session == INVALID_HANDLE || !out_handle)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_handle = 0;

    if (s->tracked_count >= VIC_MAX_TRACKED_BUFFERS)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

    const u64 addr = (u64)address;
    const u64 sz   = (u64)size;
    // Match 0063:0xc68c0 bounds strictly: 4 KiB aligned, [0x1000, 0x7FFFFFF000), no wrap.
    if (addr < 0x1000ULL || (addr & 0xFFFULL) != 0ULL || (addr - 0x1000ULL) >= 0x7FFFFFF000ULL ||
        sz   < 0x1000ULL || (sz   & 0xFFFULL) != 0ULL || (sz   - 0x1000ULL) >= 0x7FFFFFF000ULL ||
        addr + sz <= addr) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    // Verify every page in [addr, addr + sz) is mapped, writable, and not borrowed before
    // invoking 0063:0xc8fd0 (which returns rc=0 with a freed handle if NVMAP_IOC_ALLOC fails).
    u64 cur = addr;
    u64 rem = sz;
    while (rem > 0ULL) {
        MemoryInfo meminfo = {0};
        u32 pageinfo = 0;
        Result qrc = svcQueryMemory(&meminfo, &pageinfo, cur);
        if (R_FAILED(qrc) ||
            meminfo.type == MemType_Unmapped ||
            (meminfo.perm & Perm_Rw) != Perm_Rw ||
            (meminfo.attr & MemAttr_IsBorrowed) != 0u ||
            cur < meminfo.addr ||
            meminfo.size == 0ULL ||
            (cur - meminfo.addr) >= meminfo.size) {
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        }
        const u64 avail = meminfo.size - (cur - meminfo.addr);
        const u64 step  = (avail < rem) ? avail : rem;
        cur += step;
        rem -= step;
    }

    const struct {
        u64 address;
        u64 size;
    } in = { addr, sz };
    _Static_assert(sizeof(in) == 16, "vicRegisterBuffer input size");

    u32 handle = 0;
    // vic:u RegisterBuffer: TIPC cmd 101 (wire 0x75), {u64 va, u64 size} -> u32 nvmap_handle.
    Result rc = tipcDispatchInOut(&s->vic, 101, in, handle);
    if (R_FAILED(rc)) return rc;
    if (handle == 0u) return MAKERESULT(Module_Libnx, LibnxError_IoError);

    const u32 idx = s->tracked_count++;
    s->tracked_handles[idx] = handle;
    s->tracked_sizes[idx]   = sz;
    if ((addr & 0x1000ULL) != 0ULL)
        s->tracked_odd4k_mask |= (1u << idx);
    else
        s->tracked_odd4k_mask &= ~(1u << idx);
    *out_handle = handle;
    return 0;
}

Result vicUnregisterBuffer(VicSession* s, u32 handle) {
    if (!s || s->vic.session == INVALID_HANDLE || handle == 0u)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    // Only unregister handles tracked on this session so a double-free never faults 0063:0xc7e40.
    u32 found = VIC_MAX_TRACKED_BUFFERS;
    for (u32 i = 0; i < s->tracked_count; ++i) {
        if (s->tracked_handles[i] == handle) {
            found = i;
            break;
        }
    }
    if (found == VIC_MAX_TRACKED_BUFFERS)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);

    const u32 last = s->tracked_count - 1u;
    s->tracked_handles[found] = s->tracked_handles[last];
    s->tracked_sizes[found]   = s->tracked_sizes[last];
    const u32 last_odd        = (s->tracked_odd4k_mask >> last) & 1u;
    s->tracked_odd4k_mask     = (s->tracked_odd4k_mask & ~(1u << found)) | (last_odd << found);
    s->tracked_odd4k_mask    &= ~(1u << last);
    s->tracked_handles[last]  = 0u;
    s->tracked_sizes[last]    = 0ULL;
    s->tracked_count          = last;

    return _vicUnregisterRaw(&s->vic, handle);
}

Result vicSubmitJob(VicSession* s, const VicJob* job, VicFence* out_fence) {
    if (!s || s->vic.session == INVALID_HANDLE || !job || !out_fence)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memset(out_fence, 0, sizeof(*out_fence));
    if (!vicValidateJob(job))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    // Verify dst + all enabled layer buffers are registered, properly aligned, and large enough
    // for 0063:0x1f3d00 (undersized buffers trap 0063:0xc89fc udf #0x8006).
    if (!_vicCheckTrackedSurface(s, job->dst_handle, job->dst_offset,
                                 job->dst_width, job->dst_height, job->dst_format)) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    for (u32 i = 0; i < VIC_MAX_LAYERS; ++i) {
        const VicLayer* l = &job->layers[i];
        if ((l->flags & VicLayerFlag_Enable) != 0u) {
            if (!_vicCheckTrackedSurface(s, l->nvmap_handle, l->offset,
                                         l->width, l->height, l->format)) {
                return MAKERESULT(Module_Libnx, LibnxError_BadInput);
            }
        }
    }

    VicFence fence = {0};
    // vic:u SubmitJob: TIPC cmd 3 (wire 0x13), 184 B VicJob -> 16 B VicFence.
    Result rc = tipcDispatchInOut(&s->vic, 3, *job, fence);
    if (R_SUCCEEDED(rc)) *out_fence = fence;
    return rc;
}

Result vicGetSyncptValue(VicSession* s, u32 syncpt_id, u64* out_value, u8* out_is_64bit) {
    if (!s || s->syncpt.session == INVALID_HANDLE || !out_value)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    struct NX_PACKED {
        u64 value;
        u8  is_64bit;
        u8  pad[3];
    } out = { 0, 0, { 0, 0, 0 } };
    _Static_assert(sizeof(out) == 12, "vicGetSyncptValue output size");

    // syncpt:s GetValue: TIPC cmd 103 (wire 0x77), u32 syncpt_id -> {u64 val, u8 is_64bit}.
    Result rc = tipcDispatchInOut(&s->syncpt, 103, syncpt_id, out);
    if (R_SUCCEEDED(rc)) {
        *out_value = out.value;
        if (out_is_64bit) *out_is_64bit = out.is_64bit;
    }
    return rc;
}

Result vicWaitFence(VicSession* s, const VicFence* fence, u64 timeout_ns) {
    if (!s || s->syncpt.session == INVALID_HANDLE)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (!fence || vicFenceIsEmpty(fence))
        return 0;

    const u64 start_tick = armGetSystemTick();
    const u64 timeout_ticks = (timeout_ns == UINT64_MAX) ? UINT64_MAX : armNsToTicks(timeout_ns);

    for (;;) {
        u64 cur = 0;
        u8  is64 = 0;
        Result rc = vicGetSyncptValue(s, fence->syncpt_id, &cur, &is64);
        if (R_FAILED(rc)) return rc;
        if (vicFenceIsReached(fence, cur, is64)) return 0;

        if (timeout_ticks != UINT64_MAX && (armGetSystemTick() - start_tick) >= timeout_ticks)
            return KERNELRESULT(TimedOut);

        svcSleepThread(50000ULL); // 50 us backoff (typical VIC job finishes in 300..800 us)
    }
}

Result vicSubmitAndWait(VicSession* s, const VicJob* job, u64 timeout_ns) {
    VicFence fence = {0};
    Result rc = vicSubmitJob(s, job, &fence);
    if (R_FAILED(rc)) return rc;
    return vicWaitFence(s, &fence, timeout_ns);
}
