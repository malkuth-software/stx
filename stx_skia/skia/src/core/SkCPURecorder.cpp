/*
 * Copyright 2025 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include "include/core/SkCPURecorder.h"

#include "include/core/SkTypes.h"
#include "src/core/SkCPUContextImpl.h"
#include "src/core/SkGraphicsLifetime.h"
#include "src/core/SkProcessSlot.h"

#include <memory>

namespace skcpu {

// The process-wide recorder, made on first use; surfaces and devices borrow it.
// SkGraphics::Shutdown() deletes it, before the context that made it.
static Recorder* make_recorder() {
    Recorder* recorder = (*ContextImpl::TODO()).makeRecorder().release();
    return recorder;
}

static SkProcessSlot<Recorder>& recorder_slot() {
    static constinit SkProcessSlot<Recorder> gRecorder;
    return gRecorder;
}

Recorder* Recorder::TODO() {
    SkGraphicsCheckRunning();
    Recorder* recorder = recorder_slot().get(&make_recorder);
    return recorder;
}

}  // namespace skcpu

void SkCPURecorderRelease() {
    delete skcpu::recorder_slot().take();
}
