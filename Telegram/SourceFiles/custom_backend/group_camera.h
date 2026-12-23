#pragma once

#include "calls/group/calls_group_call.h"
#include "calls/group/calls_group_common.h"
#include "custom_backend/native_runtime.h"
#include <tgcalls/group/GroupInstanceCustomImpl.h>

namespace CustomBackend {

inline bool GroupCameraEnabled() {
	static const auto enabled = !qEnvironmentVariableIsSet(
		"FOXMES_DISABLE_GROUP_CAMERA_ADAPTATION");
	return enabled;
}

inline void ConfigureGroupCamera(tgcalls::GroupInstanceDescriptor &descriptor) {
	descriptor.adaptiveCamera = GroupCameraEnabled();
}

inline void AdjustGroupCameraQuality(
		Calls::VideoEndpointType type,
		bool broadcast,
		int shortSide,
		qreal pixelRatio,
		Calls::Group::VideoQuality &quality) {
	using Quality = Calls::Group::VideoQuality;
	if (broadcast || type != Calls::VideoEndpointType::Camera
			|| !GroupCameraEnabled()) {
		return;
	}

	const auto pixels = shortSide * pixelRatio;
	if (pixels > 400) {
		quality = Quality::Full;
	} else if (pixels > 200 && quality == Quality::Thumbnail) {
		quality = Quality::Medium;
	}
}

}
