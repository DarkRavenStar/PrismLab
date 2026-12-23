// Source/Render/CameraControls.cpp
// The camera arithmetic of the material preview and the model viewer.

#include "CameraControls.h"

#include <algorithm>
#include <cmath>

namespace
{
	// Radians of `offset`, from a target to an eye, above the horizon.
	f32 ElevationOf(core::Vec3 offset)
	{
		return std::atan2(offset.y, std::sqrt(offset.x * offset.x + offset.z * offset.z));
	}

	// The distance scale after `wheelNotches`, kept between `minimum` and `maximum`.
	f32 ZoomedDistanceScale(f32 distanceScale, f32 wheelNotches, f32 minimum, f32 maximum)
	{
		const f32 factor = std::exp(-wheelNotches * render::CAMERA_ZOOM_PER_NOTCH);

		return std::clamp(distanceScale * factor, minimum, maximum);
	}
} // namespace

namespace render
{
	core::Vec3 PreviewRestingEye(MeshShape shape)
	{
		return shape == MeshShape::PLANE ? core::Vec3
		{
			.x = 0.0f,
			.y = 1.5f,
			.z = 2.3f,
		}
										 : core::Vec3
										 {
										 	.x = 0.0f,
										 	.y = 0.55f,
										 	.z = 2.7f,
										 };
	}

	void TiltPreviewCamera(PreviewCamera& camera, core::Vec3 restingEye, f32 dragY)
	{
		// The stored pitch stops at the limit too, so that dragging back acts at once.
		const f32 restingElevation = ElevationOf(restingEye);
		camera.m_Pitch = std::clamp
		(
			camera.m_Pitch + dragY * CAMERA_RADIANS_PER_PIXEL,
			-CAMERA_ELEVATION_LIMIT - restingElevation,
			CAMERA_ELEVATION_LIMIT - restingElevation
		);
	}

	void ZoomPreviewCamera(PreviewCamera& camera, f32 wheelNotches)
	{
		camera.m_DistanceScale =
			ZoomedDistanceScale(camera.m_DistanceScale, wheelNotches, PREVIEW_MIN_DISTANCE_SCALE, PREVIEW_MAX_DISTANCE_SCALE);
	}

	void PanPreviewCamera(PreviewCamera& camera, f32 dragX, f32 dragY)
	{
		// The camera moves against a sideways drag and with a downward one (screen y points down): the shape follows.
		const f32 unitsPerPixel = PREVIEW_PAN_PER_PIXEL * camera.m_DistanceScale;
		// The stored pan stops at the limit too, so that dragging back acts at once.
		camera.m_PanRight = std::clamp(camera.m_PanRight - dragX * unitsPerPixel, -PREVIEW_PAN_LIMIT, PREVIEW_PAN_LIMIT);

		camera.m_PanUp = std::clamp(camera.m_PanUp + dragY * unitsPerPixel, -PREVIEW_PAN_LIMIT, PREVIEW_PAN_LIMIT);
	}

	CameraPlacement PlacePreviewCamera(core::Vec3 restingEye, const PreviewCamera& camera)
	{
		// The resting view is returned as it is: recomputing it could change the last bits of the picture.
		if (camera == PreviewCamera{})
		{
			CameraPlacement resting;
			resting.m_Eye = restingEye;

			return resting;
		}

		// The whole elevation is limited, not the pitch alone: the resting view is above the horizon already.
		const f32 elevation =
			std::clamp(ElevationOf(restingEye) + camera.m_Pitch, -CAMERA_ELEVATION_LIMIT, CAMERA_ELEVATION_LIMIT);

		const f32 distance = core::Length(restingEye) * camera.m_DistanceScale;
		// From the target to the eye, in the vertical plane of the resting view: sideways drags turn the shape instead.
		const core::Vec3 offset = core::Vec3
		{
			.x = 0.0f,
			.y = std::sin(elevation),
			.z = std::cos(elevation),
		} * distance;
		const core::Vec3 forward = core::Normalize(offset * -1.0f);
		const core::Vec3 right = core::Normalize(core::Cross
		(
			forward,
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			}
		));

		const core::Vec3 up = core::Cross(right, forward);
		const core::Vec3 target = right * camera.m_PanRight + up * camera.m_PanUp;

		return { .m_Eye = target + offset, .m_Target = target };
	}

	f32 TurnAngle(f32 angle, f32 radians)
	{
		return std::remainder(angle + radians, 2.0f * core::PI);
	}

	void DragViewerOrbit(ViewerOrbit& orbit, f32 dragX, f32 dragY)
	{
		// The camera circles against a sideways drag and rises with a downward one: the model follows the pointer.
		orbit.m_Yaw = TurnAngle(orbit.m_Yaw, -dragX * CAMERA_RADIANS_PER_PIXEL);
		orbit.m_Pitch =
			std::clamp(orbit.m_Pitch + dragY * CAMERA_RADIANS_PER_PIXEL, -CAMERA_ELEVATION_LIMIT, CAMERA_ELEVATION_LIMIT);
	}

	void ZoomViewerOrbit(ViewerOrbit& orbit, f32 wheelNotches)
	{
		orbit.m_DistanceScale =
			ZoomedDistanceScale(orbit.m_DistanceScale, wheelNotches, VIEWER_MIN_DISTANCE_SCALE, VIEWER_MAX_DISTANCE_SCALE);
	}
} // namespace render
