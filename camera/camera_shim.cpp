/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * camera.venus: camera HAL module wrapper around Xiaomi's camera.xiaomi.so.
 *
 * Selected with ro.hardware.camera=venus. It loads the unmodified vendor module
 * and forwards every camera_module_t callback to it, with two changes for
 * camera 0 (rear main) and one for all single-sensor cameras:
 *
 *  - get_camera_info(): the static metadata gets the [30, 60] and [60, 60] AE
 *    target FPS ranges and a 1/60 s minimum frame duration for PRIVATE
 *    1920x1080 and 3840x2160 streams. The sensor runs those sizes at 60 fps,
 *    but the vendor metadata caps them at 30 fps, so Camera2 apps could not
 *    record 60 fps video.
 *  - configure_streams(): for a 3840x2160 (UHD) SDR video encoder stream that
 *    asked for BT.709 or the BT.2020 SDR default, the HAL returns the legacy
 *    BT.601-625 dataspace, although its output is pixel-identical to the
 *    BT.709-tagged 1080p path. The returned dataspace is re-tagged to BT.709
 *    so that the MP4 'colr' box matches the BT.709 colour info that the
 *    encoder writes into the bitstream.
 *  - Preview buffers get a colour label that matches their pixels, see
 *    preview_label.h.
 */

#define LOG_TAG "camera.venus"

#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>

#include "preview_label.h"

extern "C" {
// Filled in by the constructor below. Until it succeeds, common.id does not
// match CAMERA_HARDWARE_MODULE_ID, so libhardware rejects this module.
__attribute__((visibility("default"))) camera_module_t HAL_MODULE_INFO_SYM;
}

namespace {

constexpr const char* kRealHalPath = "/vendor/lib64/hw/camera.xiaomi.so";
constexpr const char* kUnavailableId = "camera.venus (vendor HAL not loaded)";

// Camera 0: 60 fps video at these PRIVATE (IMPLEMENTATION_DEFINED) sizes.
constexpr int kPatchedCameraId = 0;
constexpr int64_t kMinFrameDuration60Fps = 16666666;  // ns
constexpr int32_t kAddedFpsRanges[][2] = {{30, 60}, {60, 60}};
constexpr int64_t k60FpsSizes[][2] = {{1920, 1080}, {3840, 2160}};

camera_module_t* gRealModule = nullptr;  // set once, in the constructor
hw_module_methods_t gMethods = {};

// Camera 0 static metadata is patched once, on the first get_camera_info(0).
// camera_info::static_camera_characteristics must stay valid and unchanged for
// the lifetime of the module, so the patched copy is never modified or freed.
// The vendor's values may not change either, so the same copy is returned even
// if the vendor hands out a different buffer later.
std::mutex gMetadataLock;
bool gMetadataDone = false;                    // the patch has been attempted
camera_metadata_t* gMetadataPatched = nullptr;  // null: pass the vendor metadata through

bool hasFpsRange(const int32_t* ranges, size_t count, int32_t min, int32_t max) {
    for (size_t i = 0; i + 1 < count; i += 2) {
        if (ranges[i] == min && ranges[i + 1] == max) return true;
    }
    return false;
}

// Index into k60FpsSizes, or -1.
int find60FpsSize(int64_t width, int64_t height) {
    for (size_t i = 0; i < std::size(k60FpsSizes); i++) {
        if (width == k60FpsSizes[i][0] && height == k60FpsSizes[i][1]) return static_cast<int>(i);
    }
    return -1;
}

// Returns a patched copy of `src`, or nullptr if nothing needs to change or
// patching failed (failures are logged).
camera_metadata_t* buildPatchedMetadata(const camera_metadata_t* src) {
    camera_metadata_ro_entry_t fps;
    if (find_camera_metadata_ro_entry(src, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                                      &fps) != 0 ||
        fps.type != TYPE_INT32 || fps.count == 0 || fps.count % 2 != 0) {
        ALOGE("camera %d: no valid AE target FPS ranges, not patching", kPatchedCameraId);
        return nullptr;
    }
    camera_metadata_ro_entry_t durations;
    if (find_camera_metadata_ro_entry(src, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                                      &durations) != 0 ||
        durations.type != TYPE_INT64 || durations.count == 0 || durations.count % 4 != 0) {
        ALOGE("camera %d: no valid minimum frame durations, not patching", kPatchedCameraId);
        return nullptr;
    }

    constexpr size_t kMaxAddedValues = 2 * std::size(kAddedFpsRanges);
    if (fps.count > std::numeric_limits<size_t>::max() / sizeof(int32_t) - kMaxAddedValues) {
        ALOGE("camera %d: AE target FPS range count overflows", kPatchedCameraId);
        return nullptr;
    }
    std::unique_ptr<int32_t[]> ranges(new (std::nothrow) int32_t[fps.count + kMaxAddedValues]);
    std::unique_ptr<int64_t[]> minDurations(new (std::nothrow) int64_t[durations.count]);
    if (!ranges || !minDurations) {
        ALOGE("camera %d: out of memory", kPatchedCameraId);
        return nullptr;
    }

    memcpy(ranges.get(), fps.data.i32, fps.count * sizeof(int32_t));
    size_t rangeCount = fps.count;
    for (const auto& range : kAddedFpsRanges) {
        if (!hasFpsRange(ranges.get(), fps.count, range[0], range[1])) {
            ranges[rangeCount++] = range[0];
            ranges[rangeCount++] = range[1];
        }
    }

    // Entries are (format, width, height, duration) tuples. Every 60 fps size
    // must be listed for PRIVATE, otherwise the 60 fps ranges would be
    // advertised without a matching frame duration.
    memcpy(minDurations.get(), durations.data.i64, durations.count * sizeof(int64_t));
    bool found[std::size(k60FpsSizes)] = {};
    size_t lowered = 0;
    for (size_t i = 0; i < durations.count; i += 4) {
        if (minDurations[i] != HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) continue;
        const int size = find60FpsSize(minDurations[i + 1], minDurations[i + 2]);
        if (size < 0) continue;
        found[size] = true;
        if (minDurations[i + 3] > kMinFrameDuration60Fps) {
            minDurations[i + 3] = kMinFrameDuration60Fps;
            lowered++;
        }
    }
    for (size_t i = 0; i < std::size(k60FpsSizes); i++) {
        if (!found[i]) {
            ALOGE("camera %d: no PRIVATE %lldx%lld minimum frame duration, not patching",
                  kPatchedCameraId, static_cast<long long>(k60FpsSizes[i][0]),
                  static_cast<long long>(k60FpsSizes[i][1]));
            return nullptr;
        }
    }

    if (rangeCount == fps.count && lowered == 0) return nullptr;

    // The FPS range entry grows; its data may move to the end of the buffer.
    const size_t entryCapacity = get_camera_metadata_entry_count(src);
    const size_t dataCount = get_camera_metadata_data_count(src);
    const size_t extraData = calculate_camera_metadata_entry_data_size(TYPE_INT32, rangeCount);
    if (dataCount > std::numeric_limits<size_t>::max() - extraData) {
        ALOGE("camera %d: metadata size overflows", kPatchedCameraId);
        return nullptr;
    }
    camera_metadata_t* dst = allocate_camera_metadata(entryCapacity, dataCount + extraData);
    if (dst == nullptr) {
        ALOGE("camera %d: cannot allocate metadata", kPatchedCameraId);
        return nullptr;
    }

    camera_metadata_entry_t entry;
    if (append_camera_metadata(dst, src) != 0 ||
        (rangeCount != fps.count &&
         (find_camera_metadata_entry(dst, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                                     &entry) != 0 ||
          update_camera_metadata_entry(dst, entry.index, ranges.get(), rangeCount, nullptr) !=
                  0)) ||
        (lowered != 0 &&
         (find_camera_metadata_entry(dst, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                                     &entry) != 0 ||
          update_camera_metadata_entry(dst, entry.index, minDurations.get(), durations.count,
                                       nullptr) != 0))) {
        ALOGE("camera %d: cannot update metadata, not patching", kPatchedCameraId);
        free_camera_metadata(dst);
        return nullptr;
    }
    return dst;
}

int shimGetCameraInfo(int cameraId, struct camera_info* info) {
    const int ret = gRealModule->get_camera_info(cameraId, info);
    if (ret != 0 || cameraId != kPatchedCameraId || info == nullptr ||
        info->static_camera_characteristics == nullptr) {
        return ret;
    }

    {
        std::lock_guard<std::mutex> lock(gMetadataLock);
        if (gMetadataDone) {
            if (gMetadataPatched != nullptr) info->static_camera_characteristics = gMetadataPatched;
            return ret;
        }
    }

    // First call: build the copy outside the lock, then publish it.
    camera_metadata_t* patched = buildPatchedMetadata(info->static_camera_characteristics);

    std::lock_guard<std::mutex> lock(gMetadataLock);
    if (!gMetadataDone) {
        gMetadataDone = true;
        gMetadataPatched = patched;
        patched = nullptr;
    }
    // Another thread published first; this copy was never handed out.
    if (patched != nullptr) free_camera_metadata(patched);
    if (gMetadataPatched != nullptr) info->static_camera_characteristics = gMetadataPatched;
    return ret;
}

// 4K video dataspace fix (camera 0, device API 3.4 and later).
constexpr const char* kRetagCameraId = "0";
constexpr uint32_t kRetagWidth = 3840;
constexpr uint32_t kRetagHeight = 2160;
// Requested dataspaces that are re-tagged: Codec2's default for 4K SDR video
// (BT.2020 primaries, SMPTE 170M transfer, limited range) and explicit BT.709.
// HDR (PQ/HLG) and explicit BT.601 requests are left alone.
constexpr uint32_t kRetagRequested[] = {
        static_cast<uint32_t>(HAL_DATASPACE_BT2020_ITU),
        static_cast<uint32_t>(HAL_DATASPACE_V0_BT709),
};
static_assert(static_cast<uint32_t>(HAL_DATASPACE_BT2020_ITU) == 0x10c60000);
static_assert(static_cast<uint32_t>(HAL_DATASPACE_V0_BT709) == 0x10c10000);
static_assert(static_cast<uint32_t>(HAL_DATASPACE_BT601_625) == 0x102);

// Open camera devices whose operations and close() are wrapped. Each camera can
// only be open once at a time, so a few slots are plenty; a device that finds
// no free slot works unwrapped.
constexpr size_t kMaxWrappedDevices = 8;

struct WrappedDevice {
    camera3_device_t* device;  // null: free slot
    camera3_device_ops_t* realOps;
    int (*realClose)(hw_device_t*);
    camera3_device_ops_t ops;  // *realOps with the shim's functions in place
    bool retag;                // the 4K video dataspace fix applies
    std::unique_ptr<PreviewLabel> label;  // null: preview labels are left alone
};

std::mutex gDeviceLock;
WrappedDevice gDevices[kMaxWrappedDevices] = {};
// The callbacks of closed devices. Kept until as many more devices have been
// closed, in case the vendor still has a late callback under way.
std::unique_ptr<PreviewLabel> gClosedLabels[kMaxWrappedDevices];
size_t gNextClosedLabel = 0;

// Closes and keeps `label`. Call with gDeviceLock held; destroy the returned
// one, which made room for it, after releasing the lock.
[[nodiscard]] std::unique_ptr<PreviewLabel> parkLabel(std::unique_ptr<PreviewLabel> label) {
    if (label == nullptr) return nullptr;
    label->close();
    std::swap(gClosedLabels[gNextClosedLabel], label);
    gNextClosedLabel = (gNextClosedLabel + 1) % kMaxWrappedDevices;
    return label;
}

// What the framework requested for one stream, taken before the HAL can
// change it.
struct StreamRequest {
    const camera3_stream_t* stream;
    uint32_t dataSpace;
    bool retag;  // eligible for the re-tag if the HAL overrides the dataspace
};

// camera3_stream_t::physical_camera_id is deliberately not read: it is
// undefined before device API 3.5, and the HIDL 3.2/3.3 configureStreams()
// paths leave it uninitialized.
bool isRetagCandidate(const camera3_stream_t& stream) {
    if (stream.stream_type != CAMERA3_STREAM_OUTPUT ||
        stream.format != HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED ||
        (stream.usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) == 0 || stream.width != kRetagWidth ||
        stream.height != kRetagHeight) {
        return false;
    }
    const uint32_t dataSpace = static_cast<uint32_t>(stream.data_space);
    for (uint32_t allowed : kRetagRequested) {
        if (dataSpace == allowed) return true;
    }
    return false;
}

int shimInitialize(const camera3_device_t* device, const camera3_callback_ops_t* callbacks) {
    camera3_device_ops_t* realOps = nullptr;
    {
        std::lock_guard<std::mutex> lock(gDeviceLock);
        for (const WrappedDevice& wrapped : gDevices) {
            if (wrapped.device != nullptr && wrapped.device == device) {
                realOps = wrapped.realOps;
                if (wrapped.label) callbacks = wrapped.label->wrap(callbacks);
                break;
            }
        }
    }
    if (realOps == nullptr) {
        ALOGE("initialize: unknown device %p", static_cast<const void*>(device));
        return -ENODEV;
    }
    return realOps->initialize(device, callbacks);
}

int shimConfigureStreams(const camera3_device_t* device, camera3_stream_configuration_t* config) {
    camera3_device_ops_t* realOps = nullptr;
    bool retag = false;
    bool hasLabel = false;
    {
        std::lock_guard<std::mutex> lock(gDeviceLock);
        for (const WrappedDevice& wrapped : gDevices) {
            if (wrapped.device != nullptr && wrapped.device == device) {
                realOps = wrapped.realOps;
                retag = wrapped.retag;
                hasLabel = wrapped.label != nullptr;
                break;
            }
        }
    }
    if (realOps == nullptr) {
        ALOGE("configure_streams: unknown device %p", static_cast<const void*>(device));
        return -ENODEV;
    }

    // Only devices that passed the camera id and device version checks are
    // wrapped, so just the configuration itself is checked here.
    std::unique_ptr<StreamRequest[]> requests;
    uint32_t numStreams = 0;
    bool anyCandidate = false;
    if (retag && config != nullptr && config->streams != nullptr && config->num_streams > 0 &&
        config->operation_mode == CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE) {
        numStreams = config->num_streams;
        // nothrow array new returns nullptr on size overflow as well.
        requests.reset(new (std::nothrow) StreamRequest[numStreams]);
        if (!requests) {
            ALOGE("configure_streams: out of memory, dataspace fix skipped");
        } else {
            for (uint32_t i = 0; i < numStreams; i++) {
                const camera3_stream_t* stream = config->streams[i];
                requests[i] = {stream, 0, false};
                if (stream == nullptr) continue;
                requests[i].dataSpace = static_cast<uint32_t>(stream->data_space);
                requests[i].retag = isRetagCandidate(*stream);
                anyCandidate = anyCandidate || requests[i].retag;
            }
        }
    }

    PreviewLabel::Session session;
    if (hasLabel) session = PreviewLabel::prepare(config);

    const int ret = realOps->configure_streams(device, config);
    if (ret == 0 && hasLabel) {
        std::lock_guard<std::mutex> lock(gDeviceLock);
        for (const WrappedDevice& wrapped : gDevices) {
            if (wrapped.device != nullptr && wrapped.device == device && wrapped.label) {
                wrapped.label->start(std::move(session));
                break;
            }
        }
    }
    if (ret != 0 || !requests || !anyCandidate || config->streams == nullptr) return ret;

    const uint32_t count = numStreams < config->num_streams ? numStreams : config->num_streams;
    for (uint32_t i = 0; i < count; i++) {
        const StreamRequest& request = requests[i];
        camera3_stream_t* stream = config->streams[i];
        if (!request.retag || stream == nullptr || stream != request.stream) continue;
        const uint32_t returned = static_cast<uint32_t>(stream->data_space);
        if (returned != static_cast<uint32_t>(HAL_DATASPACE_BT601_625) ||
            returned == request.dataSpace) {
            continue;
        }
        stream->data_space = HAL_DATASPACE_V0_BT709;
        ALOGI("configure_streams: %ux%u video stream dataspace 0x%x -> 0x%x (requested 0x%x)",
              stream->width, stream->height, returned,
              static_cast<uint32_t>(HAL_DATASPACE_V0_BT709), request.dataSpace);
    }
    return ret;
}

int shimClose(hw_device_t* device) {
    int (*realClose)(hw_device_t*) = nullptr;
    // The vendor may still use the callbacks in here until its close() returns.
    std::unique_ptr<PreviewLabel> label;
    {
        std::lock_guard<std::mutex> lock(gDeviceLock);
        for (WrappedDevice& wrapped : gDevices) {
            if (wrapped.device == nullptr ||
                wrapped.device != reinterpret_cast<camera3_device_t*>(device)) {
                continue;
            }
            // Hand the device back to the vendor before it is freed.
            realClose = wrapped.realClose;
            label = std::move(wrapped.label);
            wrapped.device->ops = wrapped.realOps;
            device->close = wrapped.realClose;
            wrapped = {};
            break;
        }
    }
    if (realClose == nullptr) {
        ALOGE("close: unknown device %p", static_cast<void*>(device));
        return -ENODEV;
    }
    // `device` may be freed by this call; it is not touched afterwards.
    const int ret = realClose(device);
    {
        std::lock_guard<std::mutex> lock(gDeviceLock);
        label = parkLabel(std::move(label));
    }
    return ret;
}

void maybeWrapDevice(const char* id, hw_device_t* hwDevice) {
    if (id == nullptr || hwDevice == nullptr) return;
    // camera3_device_t layout: device API 3.x. The fixes are limited to 3.4 and
    // later.
    if (hwDevice->version < CAMERA_DEVICE_API_VERSION_3_4 ||
        hwDevice->version >= HARDWARE_DEVICE_API_VERSION(4, 0)) {
        return;
    }
    auto* device = reinterpret_cast<camera3_device_t*>(hwDevice);
    if (device->ops == nullptr || device->ops->configure_streams == nullptr ||
        device->ops->initialize == nullptr || hwDevice->close == nullptr ||
        hwDevice->close == shimClose) {
        return;
    }
    const bool retag = strcmp(id, kRetagCameraId) == 0;
    std::unique_ptr<PreviewLabel> label = PreviewLabel::create(id);
    if (!retag && !label) return;

    std::unique_ptr<PreviewLabel> evicted;
    std::lock_guard<std::mutex> lock(gDeviceLock);
    WrappedDevice* slot = nullptr;
    for (WrappedDevice& wrapped : gDevices) {
        if (wrapped.device == device) {
            // Stale entry for a reused address (the device is not wrapped,
            // see the close check above): replace it.
            slot = &wrapped;
            break;
        }
        if (slot == nullptr && wrapped.device == nullptr) slot = &wrapped;
    }
    if (slot == nullptr) {
        ALOGE("open: no free slot, camera %s fixes disabled for this session", id);
        return;
    }
    slot->device = device;
    slot->realOps = device->ops;
    slot->realClose = hwDevice->close;
    slot->ops = *device->ops;
    slot->ops.initialize = shimInitialize;
    slot->ops.configure_streams = shimConfigureStreams;
    slot->retag = retag;
    evicted = parkLabel(std::move(slot->label));
    slot->label = std::move(label);
    device->ops = &slot->ops;
    hwDevice->close = shimClose;
}

void shimGetVendorTagOps(vendor_tag_ops_t* ops) {
    // The vendor keeps this pointer, so it must get the caller's.
    gRealModule->get_vendor_tag_ops(ops);
    PreviewLabel::findVendorTag(ops);
}

// The vendor module expects its own hw_module_t, not this wrapper's.
int shimOpen(const hw_module_t* /* module */, const char* id, hw_device_t** device) {
    const int ret = gRealModule->common.methods->open(&gRealModule->common, id, device);
    if (ret == 0 && device != nullptr) maybeWrapDevice(id, *device);
    return ret;
}

int shimOpenLegacy(const hw_module_t* /* module */, const char* id, uint32_t halVersion,
                   hw_device_t** device) {
    const int ret = gRealModule->open_legacy(&gRealModule->common, id, halVersion, device);
    if (ret == 0 && device != nullptr) maybeWrapDevice(id, *device);
    return ret;
}

camera_module_t* loadRealModule(void* handle) {
    auto* real = static_cast<camera_module_t*>(dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR));
    if (real == nullptr) {
        const char* error = dlerror();
        ALOGE("%s has no %s: %s", kRealHalPath, HAL_MODULE_INFO_SYM_AS_STR,
              error != nullptr ? error : "unknown error");
        return nullptr;
    }
    if (real == &HAL_MODULE_INFO_SYM) {
        ALOGE("%s resolved to this wrapper", kRealHalPath);
        return nullptr;
    }
    const hw_module_t& common = real->common;
    if (common.tag != HARDWARE_MODULE_TAG || common.id == nullptr ||
        strcmp(common.id, CAMERA_HARDWARE_MODULE_ID) != 0 ||
        common.module_api_version < CAMERA_MODULE_API_VERSION_2_4) {
        ALOGE("%s is not a camera module with API 2.4 or later", kRealHalPath);
        return nullptr;
    }
    if (common.methods == nullptr || common.methods->open == nullptr ||
        real->get_number_of_cameras == nullptr || real->get_camera_info == nullptr) {
        ALOGE("%s is missing required callbacks", kRealHalPath);
        return nullptr;
    }
    return real;
}

__attribute__((constructor)) void initShim() {
    camera_module_t& hmi = HAL_MODULE_INFO_SYM;
    hmi.common.tag = HARDWARE_MODULE_TAG;
    hmi.common.id = kUnavailableId;

    void* handle = dlopen(kRealHalPath, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* error = dlerror();
        ALOGE("cannot load %s: %s", kRealHalPath, error != nullptr ? error : "unknown error");
        return;
    }
    camera_module_t* real = loadRealModule(handle);
    if (real == nullptr) {
        dlclose(handle);
        return;
    }
    // libhardware does this for modules it loads itself.
    if (real->common.dso == nullptr) real->common.dso = handle;
    gRealModule = real;

    gMethods.open = shimOpen;
    hmi.common.module_api_version = real->common.module_api_version;
    hmi.common.hal_api_version = real->common.hal_api_version;
    hmi.common.name = real->common.name;
    hmi.common.author = real->common.author;
    hmi.common.methods = &gMethods;

    // Callbacks without a module argument are forwarded as-is; unset optional
    // callbacks stay unset.
    hmi.get_number_of_cameras = real->get_number_of_cameras;
    hmi.get_camera_info = shimGetCameraInfo;
    hmi.set_callbacks = real->set_callbacks;
    hmi.get_vendor_tag_ops =
            real->get_vendor_tag_ops != nullptr ? shimGetVendorTagOps : nullptr;
    hmi.open_legacy = real->open_legacy != nullptr ? shimOpenLegacy : nullptr;
    hmi.set_torch_mode = real->set_torch_mode;
    hmi.init = real->init;
    hmi.get_physical_camera_info = real->get_physical_camera_info;
    hmi.is_stream_combination_supported = real->is_stream_combination_supported;
    hmi.notify_device_state_change = real->notify_device_state_change;

    // Publish last: libhardware accepts the module only once the id matches.
    hmi.common.id = real->common.id;
    ALOGI("wrapping %s (%s, module API %u.%u)", kRealHalPath,
          real->common.name != nullptr ? real->common.name : "unnamed",
          (real->common.module_api_version >> 8) & 0xff, real->common.module_api_version & 0xff);
}

}  // namespace
