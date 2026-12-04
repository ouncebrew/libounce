/**
 * @file videnc.h
 * @brief Native Switch 2 hardware H.264 encoder sessions, through the GSV1 root.
 * @author kurumuz
 * @copyright 2026 libounce contributors
 * @license ISC
 * @note The service runs the encoder hardware. A client writes frames into
 *       image pools that it backs with CPU memory, submits them, and receives
 *       the encoded H.264 bytes.
 */
#pragma once
#if !defined(__SWITCH2__)
#error "The video encoder is available only in a native Switch 2 build"
#endif

#include "../../switch/types.h"
#include "../../switch/sf/tipc.h"
#include "../../switch/kernel/event.h"
#include "gsv.h"

/// Number of input image slots in a \ref VidencEncoder.
#define VIDENC_MAX_IMAGES 8

/// \ref videncEncoderAcquireImage result when no slot is queued.
#define VIDENC_RESULT_NO_IMAGE MAKERESULT(111, 3703)

/// \ref videncEncoderGetOutput result when no encoded output is ready.
#define VIDENC_RESULT_NO_OUTPUT MAKERESULT(111, 3704)

/// \ref videncEncoderGetOutput result when the buffer is too small. The output stays queued.
#define VIDENC_RESULT_OUTPUT_TOO_SMALL MAKERESULT(111, 2004)

/// Input image format.
typedef enum {
    VidencInputFormat_Rgba = 1, ///< 8-bit RGBA. Pitch-linear only.
    VidencInputFormat_Nv12 = 2, ///< 8-bit Y plane and interleaved 8-bit UV plane, 4:2:0.
} VidencInputFormat;

/// Image tiling mode of an image pool.
typedef enum {
    VidencTilingMode_PitchLinear = 1, ///< Pitch-linear planes.
    VidencTilingMode_BlockLinear = 2, ///< Block-linear planes. NV12 only.
} VidencTilingMode;

/// H.264 profile.
typedef enum {
    VidencProfile_Baseline = 1, ///< Baseline.
    VidencProfile_Main     = 2, ///< Main. Every value other than 1 and 4 selects Main.
    VidencProfile_High     = 4, ///< High.
} VidencProfile;

/// H.264 level, as an OpenMAX level bit. Any other value selects 5.1.
typedef enum {
    VidencLevel_1   = 0x1,
    VidencLevel_1b  = 0x2,
    VidencLevel_1_1 = 0x4,
    VidencLevel_1_2 = 0x8,
    VidencLevel_1_3 = 0x10,
    VidencLevel_2   = 0x20,
    VidencLevel_2_1 = 0x40,
    VidencLevel_2_2 = 0x80,
    VidencLevel_3   = 0x100,
    VidencLevel_3_1 = 0x200,
    VidencLevel_3_2 = 0x400,
    VidencLevel_4   = 0x800,
    VidencLevel_4_1 = 0x1000,
    VidencLevel_4_2 = 0x2000,
    VidencLevel_5   = 0x4000,
    VidencLevel_5_1 = 0x8000,
} VidencLevel;

/// Flags of an encoded output.
typedef enum {
    VidencOutputFlag_Valid        = BIT(1), ///< Set in every output.
    VidencOutputFlag_KeyFrame     = BIT(2), ///< The output starts a key frame (OpenMAX sync frame).
    VidencOutputFlag_EndOfStream  = BIT(3), ///< The last output of the stream.
    VidencOutputFlag_CodecConfig  = BIT(4), ///< Codec configuration (OpenMAX codec config), such as SPS and PPS.
} VidencOutputFlag;

/**
 * @brief Encoder configuration: the 64-byte record of \ref videncEncoderInitialize.
 * @note Fields named param_xNN have no established meaning. Leave them zero
 *       unless you know their effect. \ref videncMakeConfig fills the others.
 */
typedef struct {
    u32 width;              ///< Width: 128 or more (only the low 16 bits are used).
    u32 height;             ///< Height: 128 or more. width * height is at most 2,073,600.
    u32 bitrate;            ///< With bitrate mode 0: the target bit rate, 64,000 to 240,000,000. Mode 1 ignores it.
    u32 bitrate_mode;       ///< 0 or 1.
    u32 param_x10;          ///< Meaning not established.
    u32 profile;            ///< \ref VidencProfile.
    u32 level;              ///< \ref VidencLevel.
    u32 hardware_profile;   ///< 0 to 4. \ref videncEncoderInitialize rejects larger values.
    s32 param_x20;          ///< Drives a periodic frame counter. Negative values count as 0.
    s32 param_x24;          ///< Used only when param_x20 > 0. Negative values count as 0.
    s32 param_x28;          ///< Meaning not established.
    s32 param_x2c;          ///< Meaning not established.
    s32 param_x30;          ///< Meaning not established.
    u8 flag_x34;            ///< Meaning not established.
    u8 flag_x35;            ///< Meaning not established.
    u8 low_buffer;          ///< Enables the encoder's low-buffer mode on both ports.
    u8 reserved_x37;        ///< Sent as zero.
    u32 param_x38;          ///< Meaning not established.
    u32 reserved_x3c;       ///< Sent as zero.
} VidencConfig;

/// An encoded output from \ref videncEncoderGetOutput.
typedef struct {
    u64 size;               ///< Bytes written to the buffer.
    u32 flags;              ///< \ref VidencOutputFlag.
    u64 remaining;          ///< Outputs still queued after this one.
    s64 timestamp_ns;       ///< Timestamp of the input, in nanoseconds (sent in microseconds).
} VidencOutput;

/// An encoder session from \ref videncOpenEncoder.
typedef struct {
    TipcService s;                          ///< Encoder session.
    bool initialized;                       ///< \ref videncEncoderInitialize succeeded.
    Event output_ready;                     ///< Signals when encoded output is ready. Clears automatically.
    struct {
        bool registered;
        bool acquired;
        u32 base_image_id;
        u32 index;
    } images[VIDENC_MAX_IMAGES];            ///< Registered image of each slot.
    GsvNativeSync reuse[VIDENC_MAX_IMAGES]; ///< Reuse dependency of each slot.
    u32 queue[VIDENC_MAX_IMAGES];           ///< Queue of slots that \ref videncEncoderAcquireImage returns.
    u32 queue_head;
    u32 queue_count;
} VidencEncoder;

/// An image pool from \ref videncImagePoolCreate.
typedef struct {
    GsvNativeMemory memory; ///< Native memory of the backing.
    u32 base_image_id;      ///< ID of image 0.
    u32 count;              ///< Number of images.
    void* backing;          ///< CPU backing.
    u64 backing_size;       ///< Size of the CPU backing.
} VidencImagePool;

///@name Creator
///@{

/**
 * @brief Initializes video encoding on the GSV1 root and opens the encoder creator session.
 * @note This initializes the GSV1 root (\ref gsvInitialize). Encoding initializes
 *       independently of decoding (\ref viddecInitialize).
 */
Result videncInitialize(void);

/// Closes the creator session and releases the root's video encoder state.
void videncExit(void);

/// Gets the creator session.
TipcService* videncGetServiceSession(void);

///@}

///@name Image pools
///@{

/**
 * @brief Fills an image preference.
 * @param[in] width Image width. Even for NV12.
 * @param[in] height Image height. Even for NV12.
 * @param[in] format Input format.
 * @param[in] tiling_mode Tiling mode. RGBA must be pitch-linear.
 * @return LibnxError_BadInput for another format or tiling mode, or block-linear RGBA.
 */
Result videncMakeImagePreference(GsvEncodeImagePreference* out, u32 width, u32 height, VidencInputFormat format, VidencTilingMode tiling_mode);

/**
 * @brief Gets the backing size and alignment for an image pool.
 * @param[out] out_size Size, rounded up to the alignment.
 * @param[out] out_alignment Alignment, at least 0x1000.
 */
Result videncGetImagePoolSize(const GsvEncodeImagePreference* preference, u32 count, u64* out_size, u64* out_alignment);

/**
 * @brief Creates an image pool in CPU backing.
 * @param[out] out Pool. Close it with \ref videncImagePoolClose.
 * @param[in] backing CPU backing, aligned as \ref videncGetImagePoolSize reports. It must
 *                    stay allocated until the pool is closed.
 * @param[in] backing_size Backing size, at least the size that \ref videncGetImagePoolSize reports.
 * @note After \ref gsvRegisterFrame, the root refuses the backing (0x280f3) until the
 *       GPU session is open (\ref gsvOpenGpu). A program that renders has both; one
 *       that only encodes can register neither.
 */
Result videncImagePoolCreate(VidencImagePool* out, const GsvEncodeImagePreference* preference, u32 count, void* backing, u64 backing_size);

/**
 * @brief Destroys the pool's images, then releases its native memory.
 * @note If the image destruction fails, the pool stays open and this returns its result.
 */
Result videncImagePoolClose(VidencImagePool* p);

/**
 * @brief Copies linear NV12 planes into an image of a pool.
 * @param[in] index Image index.
 * @param[in] y Luma plane: height rows of width bytes.
 * @param[in] y_pitch Bytes from one luma row to the next.
 * @param[in] uv Interleaved chroma plane: height / 2 rows of width bytes.
 * @param[in] uv_pitch Bytes from one chroma row to the next.
 * @note Wait for the image's reuse dependency first. The image size is the pool's.
 */
Result videncImagePoolWriteNv12(VidencImagePool* p, u32 index, const u8* y, size_t y_pitch, const u8* uv, size_t uv_pitch);

/**
 * @brief Copies RGBA rows into an image of a pool.
 * @param[in] index Image index.
 * @param[in] rgba Rows of width * 4 bytes.
 * @param[in] pitch Bytes from one row to the next.
 * @note Wait for the image's reuse dependency first.
 */
Result videncImagePoolWriteRgba(VidencImagePool* p, u32 index, const u8* rgba, size_t pitch);

/**
 * @brief Copies linear NV12 planes into an image that a CPU descriptor describes.
 * @param[in] descriptor Descriptor from \ref gsvGetEncodeCpuImageDescriptor.
 * @param[in] backing CPU backing of the image's pool.
 * @param[in] backing_size Size of the backing.
 * @note This flushes the data cache of each plane after it writes the plane.
 * @return LibnxError_BadInput for a descriptor type other than 0x0a or 0x0d, or for planes outside the backing.
 */
Result videncWriteImageNv12(const GsvCpuImageDescriptor* descriptor, void* backing, u64 backing_size, const u8* y, size_t y_pitch, const u8* uv, size_t uv_pitch);

/**
 * @brief Copies RGBA rows into an image that a CPU descriptor describes.
 * @param[in] descriptor Descriptor from \ref gsvGetEncodeCpuImageDescriptor.
 * @note This flushes the data cache of the rows after it writes them.
 * @return LibnxError_BadInput for a descriptor type other than 0x08, or for rows outside the backing.
 */
Result videncWriteImageRgba(const GsvCpuImageDescriptor* descriptor, void* backing, u64 backing_size, const u8* rgba, size_t pitch);

///@}

///@name Encoder sessions
///@{

/**
 * @brief Fills a configuration with the given size and bit rate, and zero elsewhere.
 * @note This sets bitrate mode 0, the High profile and level 5.1. Other fields
 *       are zero; tune them only with known effects.
 */
void videncMakeConfig(VidencConfig* out, u32 width, u32 height, u32 bitrate);

/**
 * @brief Opens an encoder session from the creator.
 * @param[out] out Encoder. Close it with \ref videncEncoderClose.
 * @note The service runs one encoder at a time.
 */
Result videncOpenEncoder(VidencEncoder* out);

/**
 * @brief Finalizes the encoder if it was initialized, then closes its session.
 * @note After this the service releases the work memory. Do not use or free
 *       that memory until the kernel restores its permission.
 */
void videncEncoderClose(VidencEncoder* e);

/**
 * @brief Initializes the encoder with work memory, then configures it for H.264.
 * @param[in] config Configuration.
 * @param[in] work Page-aligned work memory, given to the service as transfer memory
 *                 without CPU permission. Keep it allocated until the encoder is closed.
 * @param[in] work_size Size of the work memory: a page multiple, at least 0x4000.
 *                      The service's own screen capture gives its encoder 52 MiB.
 * @param[out] out_output_size Size of the output buffer that the encoder needs. Can be NULL.
 * @note If a step after the work memory fails, the encoder is finalized.
 */
Result videncEncoderInitialize(VidencEncoder* e, const VidencConfig* config, void* work, u64 work_size, u64* out_output_size);

/**
 * @brief Registers an image of a pool in a slot as an input of the encoder.
 * @param[in] slot Slot, 0 to 7.
 * @param[in] pool Pool of the image.
 * @param[in] index Image index in the pool.
 * @note This only records the slot and queues it with no dependency. There is no IPC.
 */
Result videncEncoderRegisterImage(VidencEncoder* e, u32 slot, const VidencImagePool* pool, u32 index);

/// Unregisters the image of a slot. There is no IPC.
Result videncEncoderUnregisterImage(VidencEncoder* e, u32 slot);

/// Starts encoding.
Result videncEncoderStart(VidencEncoder* e);

/// Stops encoding.
Result videncEncoderStop(VidencEncoder* e);

/**
 * @brief Takes the next queued slot and its reuse dependency. There is no IPC.
 * @param[out] out_slot Slot.
 * @param[out] out_reuse Reuse dependency. When it is reached, the encoder no longer reads the image.
 * @return \ref VIDENC_RESULT_NO_IMAGE when no slot is queued.
 */
Result videncEncoderAcquireImage(VidencEncoder* e, u32* out_slot, GsvNativeSync* out_reuse);

/**
 * @brief Submits an acquired slot's image for encoding.
 * @param[in] slot Slot from \ref videncEncoderAcquireImage.
 * @param[in] producer Dependency that the encoder waits for before it reads the image.
 *                     Use NULL (no dependency) when the CPU wrote it and its cache was flushed.
 * @param[in] timestamp_ns Timestamp in nanoseconds.
 * @param[in] end_of_stream This is the last input.
 * @note The slot is queued again with the reuse dependency that the encoder returns.
 */
Result videncEncoderSubmit(VidencEncoder* e, u32 slot, const GsvNativeSync* producer, s64 timestamp_ns, bool end_of_stream);

/**
 * @brief Takes the next encoded output.
 * @param[out] buffer Buffer for the encoded bytes.
 * @param[in] size Size of the buffer. Use the output size from \ref videncEncoderInitialize.
 * @param[out] out Output properties.
 * @return \ref VIDENC_RESULT_NO_OUTPUT when no output is ready: wait for
 *         \ref VidencEncoder::output_ready. \ref VIDENC_RESULT_OUTPUT_TOO_SMALL when
 *         the buffer is too small; the output stays queued.
 */
Result videncEncoderGetOutput(VidencEncoder* e, void* buffer, size_t size, VidencOutput* out);

///@}
