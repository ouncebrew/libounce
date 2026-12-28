/**
 * @file vic.h
 * @brief Native Switch 2 VIC 5.0 2D compositor (`vic:u`) and syncpoint (`syncpt:s`) services.
 * @copyright 2026 libounce contributors
 * @license ISC
 *
 * Wraps the pure-TIPC `vic:u` and `syncpt:s` services hosted by `vi2`
 * (`0400000000000063`) for hardware 2D scaling, cropping, color-space
 * conversion (`RGBA8888`/`NV12`/`YUYV`/`Y8`/`A8`), Tegra `16Bx16`
 * BlockLinear swizzling, and up-to-4-layer alpha compositing with zero 3D GPU
 * load.
 *
 * @note `vic:u` exposes one unclaimed slot (\ref VIC_SLOT_DEFAULT = `0xF0`)
 *       shared across the console (slots `1` and `2` belong to system
 *       services). Callers should open a \ref VicSession only while actively
 *       submitting work and release it with \ref vicClose when idle or
 *       suspended so other processes can acquire the `vic:u` slot cleanly.
 *
 * @note On FW 23.0.1, `0063:0xbb450` / `0xbb600` (`syncpt:s`) sets a client
 *       slot's `in_use` flag on `Open` and never clears it on session close,
 *       permanently consuming that slot until reboot; and only client IDs `2`
 *       and `3` grant `GetValue` read permissions for VIC syncpoints
 *       (`0063@0x385288` / `0x385358`; `0x71` and `0x82` have zero read masks
 *       and fail `GetValue` with `0x100f3`). To keep repeated \ref vicOpen /
 *       \ref vicClose cycles working within a process, the first readable
 *       `syncpt:s` session is cached process-wide and retained across
 *       \ref vicClose calls while `vic:u` and all registered buffers are
 *       unregistered and released on every \ref vicClose.
 */
#pragma once
#if !defined(__SWITCH2__)
#error "VIC is available only in a native Switch 2 build"
#endif

#include "../../switch/types.h"
#include "../../switch/sf/tipc.h"

#ifdef __cplusplus
extern "C" {
#endif

/// Default unclaimed `vic:u` slot ID (`0063`: slots 1 & 2 are system-reserved; `0xF0` is free).
#define VIC_SLOT_DEFAULT 0xF0u

/// Maximum number of source layers supported in a single \ref VicJob.
#define VIC_MAX_LAYERS 4u

/// Maximum number of simultaneously registered buffers tracked by one \ref VicSession.
#define VIC_MAX_TRACKED_BUFFERS 32u

/// Verified `vic:u` surface pixel formats (`0063:0xc7e80`, `0063@0x386b88`).
typedef enum VicPixelFormat {
    VicPixelFormat_Y8Pitch             = 1, ///< 8-bit luma, pitch-linear (width align 256 B).
    VicPixelFormat_YuyvPitch           = 3, ///< Packed 4:2:2 YUYV, pitch-linear (width align 256 B).
    VicPixelFormat_YuyvBlockLinear     = 4, ///< Packed 4:2:2 YUYV, 16Bx16 block-linear (width align 64 px).
    VicPixelFormat_Nv12Pitch           = 5, ///< Semi-planar 4:2:0 NV12, pitch-linear (width align 256 B).
    VicPixelFormat_Nv12BlockLinear     = 6, ///< Semi-planar 4:2:0 NV12, 16Bx16 block-linear (width align 64 px).
    VicPixelFormat_Rgba8888Pitch       = 7, ///< 32-bit RGBA8888, pitch-linear (width align 256 B / 64 px).
    VicPixelFormat_Rgba8888BlockLinear = 8, ///< 32-bit RGBA8888, 16Bx16 block-linear (width align 64 px).
    VicPixelFormat_A8Pitch             = 9, ///< 8-bit alpha, pitch-linear (width align 256 B).
} VicPixelFormat;

/// Layer enable and rectangle flags. Valid combinations are `{0, 1, 3, 5, 7}` (`0063:0xc68c0`).
typedef enum VicLayerFlag {
    VicLayerFlag_Enable  = BIT(0), ///< Layer is active. Must be set if SrcCrop or DstRect is set.
    VicLayerFlag_SrcCrop = BIT(1), ///< Sample only `{src_x, src_y, src_w, src_h}`.
    VicLayerFlag_DstRect = BIT(2), ///< Composite into `{dst_x, dst_y, dst_w, dst_h}`.
} VicLayerFlag;

/// Output background clear mode before layer 0 (`0063:0xc68c0`).
typedef enum VicClearMode {
    VicClearMode_None        = 0, ///< Do not clear destination before compositing.
    VicClearMode_OpaqueBlack = 1, ///< Clear destination to opaque black `(0, 0, 0, 255)`.
    VicClearMode_Transparent = 2, ///< Clear destination to transparent black `(0, 0, 0, 0)`.
} VicClearMode;

/// Source RGB blend factor index (`0063:0xc8be0`, `0063@0x386bd0` -> `0063:0x1f4a80` `0x3aeaec`).
typedef enum VicBlendSrcColor {
    VicBlendSrcColor_Zero        = 0, ///< `0`
    VicBlendSrcColor_One         = 1, ///< `1` (opaque copy or premultiplied source-over)
    VicBlendSrcColor_SrcAlpha    = 2, ///< `As` (straight-alpha source-over)
    VicBlendSrcColor_DstAlpha    = 3, ///< `Ad`
    VicBlendSrcColor_InvDstAlpha = 4, ///< `1 - Ad`
} VicBlendSrcColor;

/// Destination RGB blend factor index (`0063:0xc8be0`, `0063@0x386bf0` -> `0063:0x1f4a80` `0x39b830`).
typedef enum VicBlendDstColor {
    VicBlendDstColor_Zero        = 0, ///< `0` (opaque copy)
    VicBlendDstColor_One         = 1, ///< `1` (additive)
    VicBlendDstColor_DstAlpha    = 2, ///< `Ad`
    VicBlendDstColor_InvSrcAlpha = 3, ///< `1 - As` (source-over)
    VicBlendDstColor_InvDstAlpha = 4, ///< `1 - Ad`
} VicBlendDstColor;

/// Alpha channel blend factor index (`0063:0xc8be0`, `0063@0x386be4` / `0x386c04`, `0..2`).
typedef enum VicBlendAlpha {
    VicBlendAlpha_Zero = 0, ///< `0`
    VicBlendAlpha_One  = 1, ///< `1`
    VicBlendAlpha_Alt  = 2, ///< `1 - Ad` in `blend_src_a`; `1 - As` in `blend_dst_a`.
} VicBlendAlpha;

/// Valid readable `syncpt:s` client IDs (`0063:0xbb450`, `0063@0x385288`/`0x385358`).
/// Only client IDs `2` and `3` have `GetValue` read permissions (`+0x50..+0x83 = 0xFFFFFFFF`,
/// syncpoints `0..415`); `0x71` and `0x82` have all-zero read masks and return `0x100f3`.
typedef enum VicSyncptClientId {
    VicSyncptClientId_Auto  = 0, ///< Reuse process-cached handle or probe readable slots `{2, 3}`.
    VicSyncptClientId_Slot0 = 2, ///< Unclaimed readable client slot 0 (`2`).
    VicSyncptClientId_Slot1 = 3, ///< Secondary readable client slot 1 (`3`, may be claimed by system services).
} VicSyncptClientId;

/// One source layer descriptor in a \ref VicJob (`0x28` bytes, wire-exact).
typedef struct NX_PACKED VicLayer {
    u8  flags;        ///< Bitmask of \ref VicLayerFlag (`{0, 1, 3, 5, 7}`).
    u8  reserved[3];
    u16 width;        ///< Surface width in pixels (`16..16384`).
    u16 height;       ///< Surface height in pixels (`16..16384`).
    u32 format;       ///< \ref VicPixelFormat.
    u32 nvmap_handle; ///< Buffer handle from \ref vicRegisterBuffer.
    u32 offset;       ///< Byte offset inside the registered buffer.
    u16 src_x;        ///< Crop origin X (when \ref VicLayerFlag_SrcCrop is set).
    u16 src_y;        ///< Crop origin Y.
    u16 src_w;        ///< Crop width.
    u16 src_h;        ///< Crop height.
    u16 dst_x;        ///< Destination origin X (when \ref VicLayerFlag_DstRect is set).
    u16 dst_y;        ///< Destination origin Y.
    u16 dst_w;        ///< Destination width.
    u16 dst_h;        ///< Destination height.
    u8  blend_src_c;  ///< \ref VicBlendSrcColor (`0..4`).
    u8  blend_dst_c;  ///< \ref VicBlendDstColor (`0..4`).
    u8  blend_src_a;  ///< \ref VicBlendAlpha (`0..2`).
    u8  blend_dst_a;  ///< \ref VicBlendAlpha (`0..2`).
} VicLayer;

/// Wire request for `vic:u` `SubmitJob` (`0xB8` bytes / 46 words, wire-exact).
typedef struct NX_PACKED VicJob {
    u8       clear_mode;              ///< \ref VicClearMode (`0..2`).
    u8       reserved0[3];
    VicLayer layers[VIC_MAX_LAYERS];  ///< Up to 4 source layers, composited 0 -> 3.
    u16      dst_width;               ///< Destination surface width (`16..16384`).
    u16      dst_height;              ///< Destination surface height (`16..16384`).
    u32      dst_format;              ///< Destination \ref VicPixelFormat.
    u32      dst_handle;              ///< Destination buffer handle from \ref vicRegisterBuffer.
    u32      dst_offset;              ///< Destination byte offset inside the buffer.
    u32      reserved_tail;
} VicJob;

/// 16-byte syncpoint fence returned by \ref vicSubmitJob.
typedef struct NX_PACKED VicFence {
    u32 syncpt_id;    ///< Host1x syncpoint ID.
    u8  is_64bit;     ///< `1` for 64-bit monotonic comparison, `0` for signed 32-bit wraparound.
    u8  reserved[3];
    u64 threshold;    ///< Target counter value.
} VicFence;

/// Buffer byte-size and alignment requirements returned by \ref vicGetSurfaceRequirement.
typedef struct VicSurfaceRequirement {
    u64 size;         ///< Minimum surface size in bytes.
    u64 alignment;    ///< Required base alignment in bytes.
} VicSurfaceRequirement;

/// Active `vic:u` + `syncpt:s` hardware session with tracked buffer ownership.
typedef struct VicSession {
    TipcService vic;                                      ///< `vic:u` child session.
    TipcService syncpt;                                   ///< `syncpt:s` child session.
    u32         syncpt_client_id;                         ///< Claimed `syncpt:s` client ID.
    u32         tracked_count;                            ///< Active entries in \ref tracked_handles.
    u32         tracked_odd4k_mask;                       ///< Bit `i` set if buffer `i` VA is odd-4KiB aligned (not 8 KiB).
    u32         tracked_handles[VIC_MAX_TRACKED_BUFFERS]; ///< Registered nvmap handles freed on \ref vicClose.
    u64         tracked_sizes[VIC_MAX_TRACKED_BUFFERS];   ///< Registered buffer sizes in bytes (parallel to \ref tracked_handles).
} VicSession;

///@name Job and fence helpers (pure, no IPC)
///@{

/// Initializes a \ref VicJob for opaque destination output with all 4 layers disabled.
void vicJobInit(VicJob* job, u8 clear_mode,
                u16 dst_width, u16 dst_height, u32 dst_format,
                u32 dst_handle, u32 dst_offset);

/// Configures a \ref VicLayer as a full-surface opaque copy.
void vicLayerSetCopy(VicLayer* layer, u16 width, u16 height,
                     u32 format, u32 handle, u32 offset);

/// Configures a \ref VicLayer to alpha-blend into `{dst_x, dst_y, dst_w, dst_h}`.
/// @param[in] premultiplied True for premultiplied RGBA (`ONE`, `1 - As`), false for straight RGBA (`As`, `1 - As`).
void vicLayerSetBlend(VicLayer* layer, u16 width, u16 height,
                      u32 format, u32 handle, u32 offset,
                      u16 dst_x, u16 dst_y, u16 dst_w, u16 dst_h,
                      bool premultiplied);

/// Enables \ref VicLayerFlag_SrcCrop on an already-enabled \ref VicLayer.
void vicLayerSetSrcCrop(VicLayer* layer, u16 src_x, u16 src_y, u16 src_w, u16 src_h);

/// Validates a \ref VicJob against `0063` bounds before submission so invalid fields never fault the server.
bool vicValidateJob(const VicJob* job);

/// Returns true if \p fence represents an already-satisfied empty fence.
bool vicFenceIsEmpty(const VicFence* fence);

/// Returns true if \p current_value has reached \p fence's threshold (matching `0070:0x7ed50`).
bool vicFenceIsReached(const VicFence* fence, u64 current_value, u8 current_is_64bit);

///@}

///@name Session lifecycle and hardware operations
///@{

/**
 * @brief Opens the default unclaimed `vic:u` slot (\ref VIC_SLOT_DEFAULT) and a free `syncpt:s` session.
 * @param[out] out Session to initialize.
 * @return 0 on success, `0x200f3` if the VIC slot or all syncpt slots are currently claimed by another process.
 */
Result vicOpen(VicSession* out);

/**
 * @brief Opens `vic:u` and acquires `syncpt:s` with explicit slot and client IDs.
 * @param[out] out Session to initialize.
 * @param[in] vic_slot_id `vic:u` slot ID (normally \ref VIC_SLOT_DEFAULT = `0xF0`).
 * @param[in] syncpt_client_id \ref VicSyncptClientId (pass \ref VicSyncptClientId_Auto to reuse the cached handle or probe `{2, 3}`).
 */
Result vicOpenWithIds(VicSession* out, u32 vic_slot_id, u32 syncpt_client_id);

/**
 * @brief Unregisters all remaining tracked buffers (in reverse order) and closes `vic:u`.
 * @note Retains the process-cached `syncpt:s` session so subsequent \ref vicOpen calls remain usable
 *       (FW 23.0.1 `0063:0xbb600` never clears a closed `syncpt:s` slot's `in_use` flag).
 * @param[in,out] s Session to close. Safe to call on a zeroed or already-closed session.
 */
void vicClose(VicSession* s);

/// Queries the required horizontal alignment for \p format (`vic:u` command `2` / `0x12`).
/// @note For pitch formats this is bytes (256 B); for block-linear formats this is pixels (64 px).
Result vicGetWidthAlignment(VicSession* s, u32 format, u64* out_alignment);

/// Queries the minimum buffer size and alignment for a `width x height` surface (`vic:u` command `1` / `0x11`).
Result vicGetSurfaceRequirement(VicSession* s, u16 width, u16 height, u32 format,
                                VicSurfaceRequirement* out_req);

/**
 * @brief Pins a 4 KiB-aligned writable buffer for VIC DMA (`vic:u` command `101` / `0x75`).
 * @param[in,out] s Active session.
 * @param[in] address 4 KiB-aligned writable user buffer (`0x2000` / 8 KiB aligned for BlockLinear formats).
 * @param[in] size 4 KiB-aligned byte length (`>= 0x1000`).
 * @param[out] out_handle Returned nvmap handle, tracked automatically until \ref vicUnregisterBuffer or \ref vicClose.
 * @note Clean the CPU data cache (`armDCacheClean`) on input buffers before submitting jobs.
 *       Flush (`armDCacheFlush`, i.e. `dc civac`) output buffers BOTH before submission (whenever the
 *       CPU may have written or reused that memory, so dirty lines cannot write back over VIC DMA)
 *       AND after \ref vicWaitFence completes (to invalidate speculative prefetches before CPU reads).
 */
Result vicRegisterBuffer(VicSession* s, void* address, size_t size, u32* out_handle);

/**
 * @brief Unregisters a buffer previously registered on \p s (`vic:u` command `102` / `0x76`).
 * @note Refuses untracked or zero handles with `LibnxError_NotFound` to prevent server faults.
 */
Result vicUnregisterBuffer(VicSession* s, u32 handle);

/// Submits a validated \ref VicJob to VIC hardware (`vic:u` command `3` / `0x13`) and returns its completion fence.
Result vicSubmitJob(VicSession* s, const VicJob* job, VicFence* out_fence);

/// Reads the current value of a Host1x syncpoint (`syncpt:s` command `103` / `0x77`).
Result vicGetSyncptValue(VicSession* s, u32 syncpt_id, u64* out_value, u8* out_is_64bit);

/// Polls `syncpt:s` until \p fence completes or \p timeout_ns elapses (`KERNELRESULT(TimedOut)`).
Result vicWaitFence(VicSession* s, const VicFence* fence, u64 timeout_ns);

/// Submits \p job and waits up to \p timeout_ns for hardware completion.
Result vicSubmitAndWait(VicSession* s, const VicJob* job, u64 timeout_ns);

///@}

#ifdef __cplusplus
}
#endif
