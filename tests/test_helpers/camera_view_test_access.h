// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "camera_view.h"

#include <memory>
#include <utility>

namespace helix {

/// Test-only access to CameraView's stream, so a case can hand it a stream in
/// a state the public API reaches only over the network (a worker that gave
/// up, a worker wedged in a request). Requires `friend class
/// CameraViewTestAccess;` on CameraView.
class CameraViewTestAccess {
  public:
    /// Make @p stream the view's stream, as if start() had started it for @p feed.
    /// The owner CameraView hands its reap job: a job dropped unrun releases it.
    static std::shared_ptr<CameraStream> reaping_owner(std::unique_ptr<CameraStream> stream) {
        return CameraView::reaping_owner(std::move(stream));
    }
    static int leaked_streams() {
        return CameraView::leaked_streams_.load();
    }

    /// The stream @p v shows; views of one camera share it.
    static const CameraStream* stream(const CameraView& v) {
        return v.shared_ ? v.shared_->stream.get() : nullptr;
    }

    /// Streams some view still holds.
    static int live_streams() {
        int n = 0;
        for (const auto& w : CameraView::all_shared()) {
            n += w.expired() ? 0 : 1;
        }
        return n;
    }

    /// The fan-out handing @p v its frames.
    static CameraFanOut* fan_out(const CameraView& v) {
        return v.shared_ ? v.shared_->fan_out.get() : nullptr;
    }

    static void adopt(CameraView& v, std::unique_ptr<CameraStream> stream, WebcamInfo feed) {
        auto shared = std::make_shared<CameraView::Shared>();
        shared->feed = feed;
        shared->stream = std::move(stream);
        CameraView::all_shared().push_back(shared);
        v.feed_ = std::move(feed);
        v.join(std::move(shared), CameraStream::Transform{}, 0, 0, nullptr, nullptr);
    }
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
