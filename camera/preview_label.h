/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Makes the colour label of preview buffers match their pixels.
 *
 * The vendor HAL picks the pixels' YUV matrix from the tuning mode (sensor
 * mode, use case, ...), but the buffer's colour metadata from the capture
 * intent. For many preview modes the pixels are BT.709 limited range while the
 * label says BT.601 full range, so black is shown as dark grey.
 *
 * The HAL reports the tuning mode of every frame in the capture result. This
 * looks up the range that mode produces and corrects the label of preview
 * buffers just before they go to the framework. Pixels, video encoder streams,
 * and labels other than the two the HAL mixes up are left alone.
 *
 * The GPU driver reads the label only once per buffer, so a label must not
 * change while a session runs. A video session can switch from idle preview to
 * recording at any time; if those two produce different ranges, no single
 * label is right for both and the session keeps the HAL's labels.
 *
 * Streams that can go to a display overlay (SurfaceView) are the exception. The
 * display hardware converts every frame by its own dataspace, which
 * SurfaceFlinger takes from the label, so those are corrected frame by frame.
 * If such a stream is composed by the GPU after all, as for a screenshot, it can
 * still be shown with the label of the session's first frames.
 *
 * Known limit on the GPU: some modes produce the other range for the few preview frames
 * around a photo. Their label is corrected, but the GPU driver keeps the old
 * one, so those frames are shown slightly too bright or dark.
 */

#pragma once

#include <stdint.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include <hardware/camera3.h>
#include <system/camera_vendor_tags.h>

enum class PreviewRange : uint8_t { kUnknown, kFull, kLimited };

// Sensor mode, use case, feature 1, feature 2, scene, effect.
struct TuningMode {
    int32_t value[6];
};

struct RangeNode;

// One per open camera. Must outlive the vendor device: destroy it only after
// the vendor's close() has returned. This can't protect the framework's own
// callbacks from a vendor that uses them after close().
class PreviewLabel {
  public:
    // What a stream configuration means for the labels.
    struct Session {
        // The preview streams; true: the consumer can be a display overlay.
        std::map<const camera3_stream_t*, bool> previews;
        bool video = false;  // an encoder stream is configured
    };

    // Null if this camera is not handled or the buffer metadata library is
    // missing.
    static std::unique_ptr<PreviewLabel> create(const char* cameraId);

    // Finds the vendor tag that carries the tuning mode.
    static void findVendorTag(const vendor_tag_ops_t* ops);

    // Callbacks to pass to the vendor's initialize() instead of `framework`.
    const camera3_callback_ops_t* wrap(const camera3_callback_ops_t* framework);

    // Call before the vendor's configure_streams(), which replaces the
    // consumer's usage flags.
    static Session prepare(const camera3_stream_configuration_t* config);

    // Call after the vendor's configure_streams() succeeded. If it fails, the
    // previous configuration stays in use.
    void start(Session session);

    // Call after the vendor's close(). A callback that still comes in is only
    // passed on.
    void close();

    // The range the pixels of `mode` have.
    PreviewRange rangeOf(const TuningMode& mode) const;

  private:
    // Passed to the vendor HAL; found again from the callback's ops pointer.
    struct Callbacks : camera3_callback_ops_t {
        PreviewLabel* owner;
    };

    PreviewLabel(const char* cameraId, const RangeNode* nodes, size_t count, int32_t sensorModes);

    static PreviewLabel& from(const camera3_callback_ops_t* ops);
    static void onResult(const camera3_callback_ops_t* ops, const camera3_capture_result_t* result);
    static void onNotify(const camera3_callback_ops_t* ops, const camera3_notify_msg_t* msg);
    static camera3_buffer_request_status_t onRequestBuffers(
            const camera3_callback_ops_t* ops, uint32_t count,
            const camera3_buffer_request_t* requests, uint32_t* returnedCount,
            camera3_stream_buffer_ret_t* returned);
    static void onReturnBuffers(const camera3_callback_ops_t* ops, uint32_t count,
                                const camera3_stream_buffer_t* const* buffers);

    void rememberMode(uint32_t frame, const camera_metadata_t* metadata);
    bool keepsOneRange(const TuningMode& mode) const;
    void fixBuffer(uint32_t frame, const camera3_stream_buffer_t& buffer);

    const char mCameraId;
    const RangeNode* const mNodes;
    const size_t mNodeCount;
    const int32_t mSensorModes;
    Callbacks mCallbacks = {};
    const camera3_callback_ops_t* mFramework = nullptr;
    std::atomic<bool> mClosed = false;

    std::mutex mLock;
    std::map<uint32_t, TuningMode> mModes;  // by frame number, newest kFramesKept
    Session mSession;
    std::optional<bool> mSessionFixed;      // false: this session keeps the HAL's labels
    // Statistics, logged now and then.
    uint32_t mBuffers = 0, mNoMode = 0, mFixed = 0;
};
