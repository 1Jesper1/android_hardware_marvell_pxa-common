/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
// Vendor modules cannot link libcamera_client: use the camera HAL helper class.
#include <CameraMetadata.h>

namespace android {
using ::android::hardware::camera::common::helper::CameraMetadata;
}
