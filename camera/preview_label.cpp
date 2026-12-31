/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "camera.venus"

#include "preview_label.h"

#include <dlfcn.h>
#include <string.h>

#include <atomic>
#include <iterator>
#include <new>
#include <utility>

#include <hardware/gralloc.h>
#include <log/log.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>

// From qdMetaData.h
struct private_handle_t;  // gralloc's buffer handle
enum DispParamType : unsigned int;
enum DispFetchParamType : unsigned int;

// A node of the tuning mode tree that has its own colour matrix: the first
// `depth` values of the mode, and the range its matrix produces.
struct RangeNode {
    uint8_t depth;
    uint8_t value[6];
    PreviewRange range;
};

namespace {

constexpr PreviewRange kUnknown = PreviewRange::kUnknown;
constexpr PreviewRange kFull = PreviewRange::kFull;
constexpr PreviewRange kLimited = PreviewRange::kLimited;

#include "preview_range_table.h"

constexpr size_t kFramesKept = 64;

// org.quic.camera2.tuning.mode.TuningMode: a count, then (level, value) pairs,
// all int32. Level 0 is the default mode, levels 1-6 are TuningMode::value.
constexpr const char* kTuningModeSection = "org.quic.camera2.tuning.mode";
constexpr const char* kTuningModeName = "TuningMode";
constexpr size_t kTuningModeWords = 15;
std::atomic<uint32_t> gTuningModeTag = 0;

// libqdMetaData. COLOR_METADATA is a ColorMetaData; only its first four fields
// matter here, the rest (HDR metadata) is written back unchanged.
constexpr auto kSetColorMetadata = static_cast<DispParamType>(0x2);
constexpr auto kGetColorMetadata = static_cast<DispFetchParamType>(0x2);
constexpr size_t kColorMetadataSize = 0xaf4;
struct ColorLabel {
    int32_t primaries, range, transfer, matrix;
    bool operator==(const ColorLabel& o) const {
        return primaries == o.primaries && range == o.range && transfer == o.transfer &&
               matrix == o.matrix;
    }
};
// The two labels the vendor HAL uses for SDR.
constexpr ColorLabel kLabelFull = {5, 1, 6, 5};     // BT.601 625, full range
constexpr ColorLabel kLabelLimited = {1, 0, 1, 1};  // BT.709, limited range

using GetMetadataFn = int (*)(private_handle_t*, DispFetchParamType, void*);
using SetMetadataFn = int (*)(private_handle_t*, DispParamType, void*);
struct MetadataLib {
    GetMetadataFn get = nullptr;
    SetMetadataFn set = nullptr;
};

const MetadataLib& metadataLib() {
    static const MetadataLib lib = [] {
        MetadataLib l;
        void* handle = dlopen("libqdMetaData.so", RTLD_NOW | RTLD_LOCAL);
        if (handle != nullptr) {
            l.get = reinterpret_cast<GetMetadataFn>(dlsym(handle, "getMetaData"));
            l.set = reinterpret_cast<SetMetadataFn>(dlsym(handle, "setMetaData"));
        }
        if (l.get == nullptr || l.set == nullptr) {
            ALOGE("preview label: libqdMetaData is not usable");
            return MetadataLib{};
        }
        return l;
    }();
    return lib;
}

// TuningMode::value indices and values.
constexpr int kSensorMode = 0;
constexpr int kUseCase = 1;
constexpr int kFeature2 = 3;
constexpr int32_t kUseCasePreview = 0;
constexpr int32_t kUseCaseSnapshot = 1;
constexpr int32_t kUseCaseVideo = 2;
constexpr int32_t kUseCaseVideoSnapshot = 4;
// The values the HAL picks from the preview size, see GetFeatureValue() in
// com.qti.chi.override.so.
constexpr int32_t kPreviewSizeFeatures[] = {15, 16, 18};

bool isEncoder(const camera3_stream_t& stream) {
    return stream.stream_type == CAMERA3_STREAM_OUTPUT &&
           (stream.usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) != 0;
}

// Shown by the GPU or the display, and not read back by the camera, as buffers
// for zero shutter lag photos are.
bool isPreview(const camera3_stream_t& stream) {
    return stream.stream_type == CAMERA3_STREAM_OUTPUT &&
           stream.format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED && !isEncoder(stream) &&
           (stream.usage & (GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_COMPOSER)) != 0 &&
           (stream.usage & GRALLOC_USAGE_HW_CAMERA_READ) == 0;
}

}  // namespace

std::unique_ptr<PreviewLabel> PreviewLabel::create(const char* cameraId) {
    // The logical cameras (4, 5, 6, 8) switch between sensors and are left alone.
    if (cameraId == nullptr || strlen(cameraId) != 1) return nullptr;
    const RangeNode* nodes = nullptr;
    size_t count = 0;
    int32_t sensorModes = 0;  // how many the sensor has
    switch (cameraId[0]) {
        case '0':
            nodes = kWideNodes, count = std::size(kWideNodes), sensorModes = 9;
            break;
        case '1':
        case '7':
            nodes = kFrontNodes, count = std::size(kFrontNodes), sensorModes = 4;
            break;
        case '2':
            nodes = kUltraNodes, count = std::size(kUltraNodes), sensorModes = 7;
            break;
        case '3':
            nodes = kMacroNodes, count = std::size(kMacroNodes), sensorModes = 1;
            break;
        default:
            return nullptr;
    }
    if (gTuningModeTag == 0 || metadataLib().set == nullptr) return nullptr;
    return std::unique_ptr<PreviewLabel>(
            new (std::nothrow) PreviewLabel(cameraId, nodes, count, sensorModes));
}

PreviewLabel::PreviewLabel(const char* cameraId, const RangeNode* nodes, size_t count,
                           int32_t sensorModes)
    : mCameraId(cameraId[0]), mNodes(nodes), mNodeCount(count), mSensorModes(sensorModes) {}

void PreviewLabel::findVendorTag(const vendor_tag_ops_t* ops) {
    if (ops == nullptr || ops->get_tag_count == nullptr || ops->get_all_tags == nullptr ||
        ops->get_section_name == nullptr || ops->get_tag_name == nullptr ||
        ops->get_tag_type == nullptr) {
        return;
    }
    const int count = ops->get_tag_count(ops);
    if (count <= 0) return;
    std::unique_ptr<uint32_t[]> tags(new (std::nothrow) uint32_t[count]);
    if (!tags) return;
    ops->get_all_tags(ops, tags.get());
    for (int i = 0; i < count; i++) {
        const char* section = ops->get_section_name(ops, tags[i]);
        const char* name = ops->get_tag_name(ops, tags[i]);
        if (section != nullptr && name != nullptr && strcmp(section, kTuningModeSection) == 0 &&
            strcmp(name, kTuningModeName) == 0 && ops->get_tag_type(ops, tags[i]) == TYPE_BYTE) {
            gTuningModeTag = tags[i];
            return;
        }
    }
    ALOGE("preview label: no tuning mode tag");
}

const camera3_callback_ops_t* PreviewLabel::wrap(const camera3_callback_ops_t* framework) {
    if (framework == nullptr || framework->process_capture_result == nullptr ||
        framework->notify == nullptr) {
        return framework;
    }
    mFramework = framework;
    mCallbacks.owner = this;
    mCallbacks.process_capture_result = onResult;
    mCallbacks.notify = onNotify;
    // Only set for HAL buffer management (device API 3.6).
    mCallbacks.request_stream_buffers =
            framework->request_stream_buffers != nullptr ? onRequestBuffers : nullptr;
    mCallbacks.return_stream_buffers =
            framework->return_stream_buffers != nullptr ? onReturnBuffers : nullptr;
    return &mCallbacks;
}

PreviewLabel::Session PreviewLabel::prepare(const camera3_stream_configuration_t* config) {
    Session session;
    if (config == nullptr || config->streams == nullptr) return session;
    for (uint32_t i = 0; i < config->num_streams; i++) {
        const camera3_stream_t* stream = config->streams[i];
        if (stream == nullptr) continue;
        session.video = session.video || isEncoder(*stream);
        if (!isPreview(*stream)) continue;
        session.previews[stream] = (stream->usage & GRALLOC_USAGE_HW_COMPOSER) != 0;
        ALOGI("preview label: preview %ux%u, usage 0x%x", stream->width, stream->height,
              stream->usage);
    }
    return session;
}

void PreviewLabel::start(Session session) {
    std::lock_guard<std::mutex> lock(mLock);
    if (mBuffers != 0) {
        ALOGI("preview label: camera %c, %u buffers, %u without mode, %u labels fixed", mCameraId,
              mBuffers, mNoMode, mFixed);
    }
    mBuffers = mNoMode = mFixed = 0;
    mModes.clear();
    mSession = std::move(session);
    mSessionFixed.reset();
}

void PreviewLabel::close() {
    mClosed = true;
    start({});  // logs the last session's numbers
}

PreviewRange PreviewLabel::rangeOf(const TuningMode& mode) const {
    // Don't guess for modes this camera isn't known to have.
    const int32_t sensorMode = mode.value[kSensorMode];
    const int32_t useCase = mode.value[kUseCase];
    if (sensorMode < 0 || sensorMode >= mSensorModes ||
        (useCase != kUseCasePreview && useCase != kUseCaseSnapshot && useCase != kUseCaseVideo &&
         useCase != kUseCaseVideoSnapshot)) {
        return PreviewRange::kUnknown;
    }
    // The vendor walks its mode tree as far as it matches and uses the deepest
    // node with a matrix. The table keeps only nodes that change the answer.
    PreviewRange range = PreviewRange::kUnknown;
    int depth = -1;
    for (size_t i = 0; i < mNodeCount; i++) {
        const RangeNode& node = mNodes[i];
        if (node.depth <= depth) continue;
        bool match = true;
        for (int k = 0; k < node.depth && match; k++) match = mode.value[k] == node.value[k];
        if (!match) continue;
        range = node.range;
        depth = node.depth;
    }
    return range;
}

// Whether the preview keeps the range of `mode` when a video session goes from
// idle to recording or back.
bool PreviewLabel::keepsOneRange(const TuningMode& mode) const {
    if (mode.value[kUseCase] != kUseCasePreview && mode.value[kUseCase] != kUseCaseVideo) {
        return false;
    }
    const PreviewRange range = rangeOf(mode);
    for (int32_t useCase : {kUseCasePreview, kUseCaseVideo}) {
        TuningMode other = mode;
        other.value[kUseCase] = useCase;
        if (rangeOf(other) != range) return false;
        // The number of buffers per request can change at any time, and with it
        // feature 2.
        for (int32_t feature : kPreviewSizeFeatures) {
            other.value[kFeature2] = feature;
            if (rangeOf(other) != range) return false;
        }
    }
    return true;
}

PreviewLabel& PreviewLabel::from(const camera3_callback_ops_t* ops) {
    return *static_cast<const Callbacks*>(ops)->owner;
}

void PreviewLabel::rememberMode(uint32_t frame, const camera_metadata_t* metadata) {
    camera_metadata_ro_entry_t entry;
    if (find_camera_metadata_ro_entry(metadata, gTuningModeTag, &entry) != 0) return;
    int32_t words[kTuningModeWords];
    if (entry.type != TYPE_BYTE || entry.count != sizeof(words)) return;
    memcpy(words, entry.data.u8, sizeof(words));
    if (words[0] != 7) return;
    for (int level = 0; level < 7; level++) {
        if (words[1 + 2 * level] != level) return;
    }
    TuningMode mode;
    for (int i = 0; i < 6; i++) mode.value[i] = words[4 + 2 * i];

    std::lock_guard<std::mutex> lock(mLock);
    mModes[frame] = mode;
    while (mModes.size() > kFramesKept) mModes.erase(mModes.begin());
}

void PreviewLabel::fixBuffer(uint32_t frame, const camera3_stream_buffer_t& buffer) {
    if (buffer.stream == nullptr || buffer.buffer == nullptr || *buffer.buffer == nullptr ||
        buffer.status != CAMERA3_BUFFER_STATUS_OK) {
        return;
    }
    TuningMode mode;
    PreviewRange range;
    bool overlay = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        const auto stream = mSession.previews.find(buffer.stream);
        if (stream == mSession.previews.end()) return;
        overlay = stream->second;
        mBuffers++;
        // The HAL reports the mode before or with the buffer. If it ever
        // doesn't, another frame's mode could be the wrong one.
        const auto own = mModes.find(frame);
        if (own == mModes.end()) {
            mNoMode++;
            return;
        }
        mode = own->second;
        range = rangeOf(mode);
        if (range == PreviewRange::kUnknown) return;
        // Decided once, by the first frame whose range is known.
        if (!mSessionFixed) {
            mSessionFixed = !mSession.video || keepsOneRange(mode);
            if (!*mSessionFixed) {
                ALOGI("preview label: camera %c, mode %d/%d/%d/%d: video session changes range, "
                      "%s",
                      mCameraId, mode.value[0], mode.value[1], mode.value[2], mode.value[3],
                      overlay ? "labels follow each frame" : "labels left alone");
            }
        }
        if (!overlay && !*mSessionFixed) return;
    }
    const ColorLabel want = range == PreviewRange::kFull ? kLabelFull : kLabelLimited;
    const ColorLabel wrong = range == PreviewRange::kFull ? kLabelLimited : kLabelFull;

    alignas(8) uint8_t data[kColorMetadataSize];
    auto* handle = reinterpret_cast<private_handle_t*>(const_cast<native_handle_t*>(*buffer.buffer));
    if (metadataLib().get(handle, kGetColorMetadata, data) != 0) return;
    ColorLabel label;
    memcpy(&label, data, sizeof(label));
    if (!(label == wrong)) return;
    memcpy(data, &want, sizeof(want));
    if (metadataLib().set(handle, kSetColorMetadata, data) != 0) return;

    std::lock_guard<std::mutex> lock(mLock);
    if (mFixed++ == 0) {
        ALOGI("preview label: camera %c frame %u, mode %d/%d/%d/%d/%d/%d, %ux%u marked as %s", mCameraId,
              frame, mode.value[0], mode.value[1], mode.value[2], mode.value[3], mode.value[4],
              mode.value[5], buffer.stream->width, buffer.stream->height,
              range == PreviewRange::kFull ? "BT.601 full" : "BT.709 limited");
    }
}

void PreviewLabel::onResult(const camera3_callback_ops_t* ops,
                            const camera3_capture_result_t* result) {
    PreviewLabel& self = from(ops);
    if (result != nullptr && !self.mClosed) {
        if (result->result != nullptr) self.rememberMode(result->frame_number, result->result);
        if (result->output_buffers != nullptr) {
            for (uint32_t i = 0; i < result->num_output_buffers; i++) {
                self.fixBuffer(result->frame_number, result->output_buffers[i]);
            }
        }
    }
    self.mFramework->process_capture_result(self.mFramework, result);
}

void PreviewLabel::onNotify(const camera3_callback_ops_t* ops, const camera3_notify_msg_t* msg) {
    PreviewLabel& self = from(ops);
    self.mFramework->notify(self.mFramework, msg);
}

camera3_buffer_request_status_t PreviewLabel::onRequestBuffers(
        const camera3_callback_ops_t* ops, uint32_t count, const camera3_buffer_request_t* requests,
        uint32_t* returnedCount, camera3_stream_buffer_ret_t* returned) {
    PreviewLabel& self = from(ops);
    return self.mFramework->request_stream_buffers(self.mFramework, count, requests, returnedCount,
                                                   returned);
}

void PreviewLabel::onReturnBuffers(const camera3_callback_ops_t* ops, uint32_t count,
                                   const camera3_stream_buffer_t* const* buffers) {
    PreviewLabel& self = from(ops);
    self.mFramework->return_stream_buffers(self.mFramework, count, buffers);
}
