/* SPDX-License-Identifier: ISC
 * Original libounce-nx Switch 2 H.264 encoder client.
 *
 * The GSV1 root admits video encoding and moves a creator session. The
 * creator moves encoder sessions. An encoder receives work memory as transfer
 * memory and a configuration, then reads registered images of image pools
 * that the client backs with CPU memory. Each submitted image returns a
 * 16-byte reuse dependency; encoded bytes are copied into a buffer that the
 * client provides.
 *
 * Commands are named by the TIPC command ID the code dispatches (the raw
 * HIPC type minus 16).
 */
#include <string.h>
#include "switch2/services/videnc.h"
#include "kernel/svc.h"
#include "kernel/tmem.h"
#include "arm/cache.h"
#include "../../services/service_guard.h"

// Block-linear layout: a GOB is 64 bytes wide and 8 rows high (512 bytes).
#define GOB_WIDTH_BYTES   64
#define GOB_HEIGHT_ROWS   8
#define GOB_SIZE_BYTES    512

// The only codec of the encoder: H.264.
#define VIDENC_CODEC_H264 0

// MIME type that configuration sends, with its terminating zero.
static const char g_videncMime[10] = "video/avc";

_Static_assert(sizeof(VidencConfig) == 0x40, "encoder configuration record");
_Static_assert(sizeof(GsvEncodeImagePreference) == 0x40, "encoder image preference");

static TipcService g_videncCreator;
static bool g_videncGsvInitialized;

NX_GENERATE_SERVICE_GUARD(videnc);

// Root probe, then the creator.
Result _videncInitialize(void) {
    Result rc = gsvInitialize();
    if (R_FAILED(rc))
        return rc;
    g_videncGsvInitialized = true;

    rc = gsvCheckVideoEncoderAccess();
    if (R_SUCCEEDED(rc))
        rc = gsvOpenVideoEncoderCreator(&g_videncCreator);
    return rc;
}

// The creator closes before the root releases the encoder association.
static void _videncCleanup(void) {
    if (g_videncCreator.session) {
        tipcClose(&g_videncCreator);
        gsvReleaseVideoEncoderAccess();
    }
    if (g_videncGsvInitialized) {
        gsvExit();
        g_videncGsvInitialized = false;
    }
}

TipcService* videncGetServiceSession(void) {
    return &g_videncCreator;
}

//-----------------------------------------------------------------------------
// Image pools
//-----------------------------------------------------------------------------

// The first u64 selects the input format and tiling; the second holds
// width - 1 and height - 1. The rest is zero.
Result videncMakeImagePreference(GsvEncodeImagePreference* out, u32 width, u32 height, VidencInputFormat format, VidencTilingMode tiling_mode) {
    u64 selector = 0;
    if (format == VidencInputFormat_Rgba && tiling_mode == VidencTilingMode_PitchLinear)
        selector = 0x200000000ULL;
    else if (format == VidencInputFormat_Nv12 && tiling_mode == VidencTilingMode_PitchLinear)
        selector = 0x400000000ULL;
    else if (format == VidencInputFormat_Nv12 && tiling_mode == VidencTilingMode_BlockLinear)
        selector = 0x100000000ULL;
    else
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    memset(out, 0, sizeof(*out));
    out->format = selector;
    out->size = ((height - 1) & 0xFFFF) << 16 | ((width - 1) & 0xFFFF);
    return 0;
}

// The alignment is at least 0x1000, and the size is rounded up to it.
Result videncGetImagePoolSize(const GsvEncodeImagePreference* preference, u32 count, u64* out_size, u64* out_alignment) {
    u64 size = 0, alignment = 0;
    Result rc = gsvGetEncodeImagePoolSize(preference, count, &size, &alignment);
    if (R_FAILED(rc))
        return rc;

    if (alignment <= 0x1000)
        alignment = 0x1000;
    size = (size + alignment - 1) & ~(alignment - 1);
    if (out_size) *out_size = size;
    if (out_alignment) *out_alignment = alignment;
    return 0;
}

// The size query checks the preference. Then the backing becomes native
// memory, and the images are created in it.
Result videncImagePoolCreate(VidencImagePool* out, const GsvEncodeImagePreference* preference, u32 count, void* backing, u64 backing_size) {
    memset(out, 0, sizeof(*out));

    Result rc = videncGetImagePoolSize(preference, count, NULL, NULL);
    if (R_FAILED(rc))
        return rc;

    rc = gsvCreateNativeMemory(&out->memory, backing, backing_size);
    if (R_FAILED(rc))
        return rc;

    rc = gsvCreateEncodeImagePool(preference, count, out->memory.memory_id, &out->base_image_id);
    if (R_FAILED(rc)) {
        gsvDestroyNativeMemory(&out->memory);
        return rc;
    }

    out->count = count;
    out->backing = backing;
    out->backing_size = backing_size;
    return 0;
}

// The images are destroyed by their base ID, then the native memory.
Result videncImagePoolClose(VidencImagePool* p) {
    if (!p->memory.memory_id)
        return 0;

    Result rc = gsvDestroyEncodeImagePool(p->base_image_id);
    if (R_FAILED(rc))
        return rc;

    gsvDestroyNativeMemory(&p->memory);
    memset(p, 0, sizeof(*p));
    return 0;
}

static Result _videncGetDescriptor(VidencImagePool* p, u32 index, GsvCpuImageDescriptor* out) {
    if (index >= p->count)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    return gsvGetEncodeCpuImageDescriptor(p->base_image_id + index, out);
}

Result videncImagePoolWriteNv12(VidencImagePool* p, u32 index, const u8* y, size_t y_pitch, const u8* uv, size_t uv_pitch) {
    GsvCpuImageDescriptor descriptor;
    Result rc = _videncGetDescriptor(p, index, &descriptor);
    if (R_FAILED(rc))
        return rc;
    return videncWriteImageNv12(&descriptor, p->backing, p->backing_size, y, y_pitch, uv, uv_pitch);
}

Result videncImagePoolWriteRgba(VidencImagePool* p, u32 index, const u8* rgba, size_t pitch) {
    GsvCpuImageDescriptor descriptor;
    Result rc = _videncGetDescriptor(p, index, &descriptor);
    if (R_FAILED(rc))
        return rc;
    return videncWriteImageRgba(&descriptor, p->backing, p->backing_size, rgba, pitch);
}

//-----------------------------------------------------------------------------
// CPU writes
//-----------------------------------------------------------------------------

// Block-linear layout. Blocks are block[2] elements (64 bytes, one GOB) wide
// and block[3] rows high, in rows of block[0] blocks; the block index is 16
// bits. In a 512-byte GOB, the byte at (x, y) is at
// (x / 32) * 256 + ((y / 4) % 2) * 128 + ((x / 16) % 2) * 64 + (y % 4) * 16 + x % 16.
// This is the layout that the decoder's reader (viddec.c) copies from.

// Copies pitch-linear rows into one GOB, in its memory order: 32 runs of 16
// bytes. width and height clip the GOB at the edge of the image.
static void _videncWriteGob(u8* gob, const u8* in, size_t in_pitch, u32 width, u32 height) {
    for (u32 run = 0; run < GOB_SIZE_BYTES / 16; run++) {
        const u32 row = ((run >> 3) & 1) * 4 + (run & 3);
        const u32 x = ((run >> 4) * 2 + ((run >> 2) & 1)) * 16;
        if (row >= height || x >= width)
            continue;
        const u32 bytes = width - x < 16 ? width - x : 16;
        memcpy(gob + run * 16, in + row * in_pitch + x, bytes);
    }
}

// Copies pitch-linear rows into a block-linear plane. A block is one GOB
// wide and block[3] rows high; the GOBs are written in memory order.
static void _videncWriteBlockLinear(const GsvCpuImagePlane* plane, u8* backing, u32 element_bytes,
                                    u32 elements, u32 rows, const u8* in, size_t in_pitch) {
    const u32 row_bytes = elements * element_bytes;
    const u32 blocks_across = plane->block[0];
    const u32 block_height = plane->block[3];
    const size_t block_bytes = (size_t)GOB_WIDTH_BYTES * block_height;
    const u32 block_rows = (rows + block_height - 1) / block_height;
    const u32 gob_columns = (row_bytes + GOB_WIDTH_BYTES - 1) / GOB_WIDTH_BYTES;

    for (u32 block_row = 0; block_row < block_rows; block_row++) {
        for (u32 column = 0; column < gob_columns; column++) {
            const u32 block = (block_row * blocks_across + column) & 0xFFFF;
            u8* block_data = backing + plane->offset + block * block_bytes;
            const u32 x = column * GOB_WIDTH_BYTES;
            const u32 width = row_bytes - x < GOB_WIDTH_BYTES ? row_bytes - x : GOB_WIDTH_BYTES;
            for (u32 gob = 0; gob < block_height / GOB_HEIGHT_ROWS; gob++) {
                const u32 y = block_row * block_height + gob * GOB_HEIGHT_ROWS;
                if (y >= rows)
                    break;
                const u32 height = rows - y < GOB_HEIGHT_ROWS ? rows - y : GOB_HEIGHT_ROWS;
                _videncWriteGob(block_data + gob * GOB_SIZE_BYTES, in + (size_t)y * in_pitch + x, in_pitch,
                                width, height);
            }
        }
    }
}

static void _videncWritePitchLinear(const GsvCpuImagePlane* plane, u8* backing, u32 row_bytes, u32 rows,
                                    const u8* in, size_t in_pitch) {
    for (u32 y = 0; y < rows; y++)
        memcpy(backing + plane->offset + y * plane->pitch, in + y * in_pitch, row_bytes);
}

// A block-linear plane must cover the image with its blocks, and its span
// must hold all of its blocks.
static bool _videncBlockLinearCovers(const GsvCpuImagePlane* plane, u32 element_bytes, u32 elements, u32 rows) {
    const u64 blocks_across = plane->block[0], block_rows = plane->block[1];
    const u64 block_width = plane->block[2], block_height = plane->block[3];
    if (!block_width || !block_height || block_width * element_bytes != GOB_WIDTH_BYTES || block_height % GOB_HEIGHT_ROWS)
        return false;
    if (blocks_across * block_width < elements || block_rows * block_height < rows)
        return false;
    return blocks_across * block_rows * GOB_WIDTH_BYTES * block_height <= plane->span;
}

static bool _videncPitchLinearCovers(const GsvCpuImagePlane* plane, u32 row_bytes, u32 rows) {
    return plane->pitch >= row_bytes && (rows == 0 || plane->pitch * (rows - 1) + row_bytes <= plane->span);
}

// Luma has one byte per element. Chroma has two (U, V) per element, with
// half the width and height. Each plane's data cache is flushed after it is
// written, so that the encoder reads the written bytes.
Result videncWriteImageNv12(const GsvCpuImageDescriptor* descriptor, void* backing, u64 backing_size, const u8* y, size_t y_pitch, const u8* uv, size_t uv_pitch) {
    const u32 width = (u32)descriptor->width_minus_one + 1;
    const u32 height = (u32)descriptor->height_minus_one + 1;
    const GsvCpuImagePlane* y_plane = &descriptor->planes[0];
    const GsvCpuImagePlane* uv_plane = &descriptor->planes[1];
    const bool block_linear = descriptor->type == GsvCpuImageType_Nv12BlockLinear;

    if (descriptor->type != GsvCpuImageType_Nv12PitchLinear && !block_linear)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if ((u64)y_plane->offset + y_plane->span > backing_size || (u64)uv_plane->offset + uv_plane->span > backing_size)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    const bool covered = block_linear
        ? _videncBlockLinearCovers(y_plane, 1, width, height) && _videncBlockLinearCovers(uv_plane, 2, width / 2, height / 2)
        : _videncPitchLinearCovers(y_plane, width, height) && _videncPitchLinearCovers(uv_plane, width, height / 2);
    if (!covered)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    u8* base = (u8*)backing;
    if (block_linear) {
        _videncWriteBlockLinear(y_plane, base, 1, width, height, y, y_pitch);
        _videncWriteBlockLinear(uv_plane, base, 2, width / 2, height / 2, uv, uv_pitch);
    } else {
        _videncWritePitchLinear(y_plane, base, width, height, y, y_pitch);
        _videncWritePitchLinear(uv_plane, base, width, height / 2, uv, uv_pitch);
    }
    armDCacheFlush(base + y_plane->offset, y_plane->span);
    armDCacheFlush(base + uv_plane->offset, uv_plane->span);
    return 0;
}

// One plane of width * 4 bytes per row, at the first plane's offset and
// pitch. The rows' data cache is flushed after they are written.
Result videncWriteImageRgba(const GsvCpuImageDescriptor* descriptor, void* backing, u64 backing_size, const u8* rgba, size_t pitch) {
    const u32 width = (u32)descriptor->width_minus_one + 1;
    const u32 height = (u32)descriptor->height_minus_one + 1;
    const GsvCpuImagePlane* plane = &descriptor->planes[0];
    const u32 row_bytes = width * 4;

    if (descriptor->type != GsvCpuImageType_RgbaPitchLinear || plane->pitch < row_bytes)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    const u64 end = (u64)plane->offset + plane->pitch * (height - 1) + row_bytes;
    if (end > backing_size)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    u8* base = (u8*)backing;
    _videncWritePitchLinear(plane, base, row_bytes, height, rgba, pitch);
    armDCacheFlush(base + plane->offset, end - plane->offset);
    return 0;
}

//-----------------------------------------------------------------------------
// Encoder sessions
//-----------------------------------------------------------------------------

void videncMakeConfig(VidencConfig* out, u32 width, u32 height, u32 bitrate) {
    memset(out, 0, sizeof(*out));
    out->width = width;
    out->height = height;
    out->bitrate = bitrate;
    out->bitrate_mode = 0;
    out->profile = VidencProfile_High;
    out->level = VidencLevel_5_1;
}

// Creator command 1: no input; moves the encoder session.
Result videncOpenEncoder(VidencEncoder* out) {
    memset(out, 0, sizeof(*out));
    Handle h = INVALID_HANDLE;

    Result rc = tipcDispatch(&g_videncCreator, 1,
        .out_handle_attrs = { SfOutHandleAttr_HipcMove },
        .out_handles = &h,
    );
    if (R_SUCCEEDED(rc)) tipcCreate(&out->s, h);
    return rc;
}

// Encoder command 112 finalizes; its reply has no data words and no result.
// The session closes after it.
static void _videncEncoderFinalize(VidencEncoder* e) {
    tipcDispatchWithoutResult(&e->s, 112);
    e->initialized = false;
}

void videncEncoderClose(VidencEncoder* e) {
    if (e->initialized) {
        if (e->output_ready.revent != INVALID_HANDLE)
            eventClose(&e->output_ready);
        _videncEncoderFinalize(e);
    }
    if (e->s.session)
        tipcClose(&e->s);
    memset(e, 0, sizeof(*e));
}

// Encoder command 101: the MIME type as a mapped input buffer, then the
// 64-byte configuration record. Command 4 copies the output-ready event,
// which clears automatically. Command 102 returns 16 bytes; the first u32 is
// the output buffer size.
static Result _videncEncoderConfigure(VidencEncoder* e, const VidencConfig* config, u64* out_output_size) {
    VidencConfig record = *config;
    record.width &= 0xFFFF;
    record.height &= 0xFFFF;
    record.reserved_x37 = 0;
    record.reserved_x3c = 0;

    Result rc = tipcDispatchIn(&e->s, 101, record,
        .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
        .buffers = { { g_videncMime, sizeof(g_videncMime) } },
    );
    if (R_FAILED(rc))
        return rc;

    Handle event = INVALID_HANDLE;
    rc = tipcDispatch(&e->s, 4,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &event,
    );
    if (R_FAILED(rc))
        return rc;
    eventLoadRemote(&e->output_ready, event, true);

    struct {
        s32 size;
        u8 reserved[12];
    } requirement = {};
    rc = tipcDispatchOut(&e->s, 102, requirement);
    if (R_SUCCEEDED(rc) && out_output_size)
        *out_output_size = (u64)(s64)requirement.size;
    return rc;
}

// Encoder command 100: the transfer memory as a COPY handle; u64 size, then
// the u32 codec (0, H.264). The transfer memory has no CPU permission. The
// local handle closes after the configuration; the service keeps its own
// reference. If configuration fails after the work memory, the encoder is
// finalized.
Result videncEncoderInitialize(VidencEncoder* e, const VidencConfig* config, void* work, u64 work_size, u64* out_output_size) {
    if (config->hardware_profile > 4)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    TransferMemory tmem;
    Result rc = tmemCreateFromMemory(&tmem, work, work_size, Perm_None);
    if (R_FAILED(rc))
        return rc;

    const struct {
        u64 work_size;
        u32 codec;
    } NX_PACKED in = { work_size, VIDENC_CODEC_H264 };
    rc = tipcDispatchIn(&e->s, 100, in,
        .in_num_handles = 1,
        .in_handles = { tmem.handle },
    );
    if (R_SUCCEEDED(rc)) {
        e->initialized = true;
        rc = _videncEncoderConfigure(e, config, out_output_size);
        if (R_FAILED(rc)) {
            if (e->output_ready.revent != INVALID_HANDLE)
                eventClose(&e->output_ready);
            _videncEncoderFinalize(e);
        }
    }

    tmemCloseHandle(&tmem);
    return rc;
}

static void _videncQueueSlot(VidencEncoder* e, u32 slot) {
    e->queue[(e->queue_head + e->queue_count) % VIDENC_MAX_IMAGES] = slot;
    e->queue_count++;
}

// Registration only records the slot; no request is sent.
Result videncEncoderRegisterImage(VidencEncoder* e, u32 slot, const VidencImagePool* pool, u32 index) {
    if (slot >= VIDENC_MAX_IMAGES || e->images[slot].registered || index >= pool->count)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    e->images[slot].registered = true;
    e->images[slot].acquired = false;
    e->images[slot].base_image_id = pool->base_image_id;
    e->images[slot].index = index;
    memset(&e->reuse[slot], 0, sizeof(e->reuse[slot]));
    _videncQueueSlot(e, slot);
    return 0;
}

// An unregistered slot that is still queued is dropped when it is acquired.
Result videncEncoderUnregisterImage(VidencEncoder* e, u32 slot) {
    if (slot >= VIDENC_MAX_IMAGES || !e->images[slot].registered)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    e->images[slot].registered = false;
    e->images[slot].acquired = false;
    return 0;
}

// Encoder commands 5 (start) and 206 (stop): no input.
Result videncEncoderStart(VidencEncoder* e) {
    return tipcDispatch(&e->s, 5);
}

Result videncEncoderStop(VidencEncoder* e) {
    return tipcDispatch(&e->s, 206);
}

Result videncEncoderAcquireImage(VidencEncoder* e, u32* out_slot, GsvNativeSync* out_reuse) {
    while (e->queue_count) {
        const u32 slot = e->queue[e->queue_head];
        e->queue_head = (e->queue_head + 1) % VIDENC_MAX_IMAGES;
        e->queue_count--;
        if (!e->images[slot].registered)
            continue;

        e->images[slot].acquired = true;
        *out_slot = slot;
        *out_reuse = e->reuse[slot];
        return 0;
    }
    return VIDENC_RESULT_NO_IMAGE;
}

// Encoder command 108: a 64-byte record: base image ID, image index, the
// 16-byte producer dependency, the timestamp in nanoseconds, the
// end-of-stream byte, then zeros (+0x22 can hold a rectangle of four u16;
// this sends zero). The reply has 32 bytes; the first 16 are
// the reuse dependency. The slot is queued again with it.
Result videncEncoderSubmit(VidencEncoder* e, u32 slot, const GsvNativeSync* producer, s64 timestamp_ns, bool end_of_stream) {
    if (slot >= VIDENC_MAX_IMAGES || !e->images[slot].registered || !e->images[slot].acquired)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    struct {
        u32 base_image_id;
        u32 index;
        GsvNativeSync producer;
        s64 timestamp_ns;
        u8 end_of_stream;
        u8 reserved_x21[31];
    } in = {
        .base_image_id = e->images[slot].base_image_id,
        .index = e->images[slot].index,
        .timestamp_ns = timestamp_ns,
        .end_of_stream = end_of_stream ? 1 : 0,
    };
    if (producer)
        in.producer = *producer;
    struct {
        GsvNativeSync reuse;
        u8 reserved[16];
    } out = {};

    Result rc = tipcDispatchInOut(&e->s, 108, in, out);
    if (R_FAILED(rc))
        return rc;

    e->images[slot].acquired = false;
    e->reuse[slot] = out.reuse;
    _videncQueueSlot(e, slot);
    return 0;
}

// Encoder command 110: the buffer as a mapped output buffer, no input. The
// reply has four u64: byte count, outputs still queued, flags and the
// timestamp in microseconds.
Result videncEncoderGetOutput(VidencEncoder* e, void* buffer, size_t size, VidencOutput* out) {
    struct {
        u64 size;
        u64 remaining;
        u64 flags;
        u64 timestamp_us;
    } reply = {};

    Result rc = tipcDispatchOut(&e->s, 110, reply,
        .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias },
        .buffers = { { buffer, size } },
    );
    if (R_FAILED(rc))
        return rc;

    out->size = reply.size;
    out->flags = (u32)reply.flags;
    out->remaining = reply.remaining;
    out->timestamp_ns = (s64)reply.timestamp_us * 1000;
    return 0;
}
