// Source/Render/Tests/CameraControlsTests.cpp
// The preview and model viewer cameras under mouse input: the resting views, the pan, the elevation and distance limits.
#include <cmath>

#include "doctest/doctest.h"

#include "Render/CameraControls.h"

using namespace render;

namespace
{
	constexpr f32 TOLERANCE = 1e-5f; // world units or radians
	constexpr f32 FAR_DRAG = 10000.0f; // pixels, far past every limit
	constexpr f32 FAR_WHEEL = 1000.0f; // notches, far past every limit
	constexpr f32 DRAG_X = 100.0f; // pixels to the right
	constexpr f32 DRAG_Y = 50.0f; // pixels down

	bool IsNear(f32 value, f32 expected)
	{
		return std::fabs(value - expected) <= TOLERANCE;
	}

	// Radians of the eye above the horizon through the target; past straight overhead it exceeds a quarter turn.
	f32 ElevationOfPlacement(const CameraPlacement& placement)
	{
		const core::Vec3 offset = placement.m_Eye - placement.m_Target;
		return std::atan2(offset.y, offset.z);
	}
} // namespace

TEST_CASE("PreviewCameraWithoutInputKeepsTheRestingViewBitForBit")
{
	for (const MeshShape shape : { MeshShape::SPHERE, MeshShape::PLANE })
	{
		CAPTURE(static_cast<u32>(shape));
		const core::Vec3 restingEye = PreviewRestingEye(shape);
		PreviewCamera camera;
		TiltPreviewCamera(camera, restingEye, 0.0f);
		ZoomPreviewCamera(camera, 0.0f);
		PanPreviewCamera(camera, 0.0f, 0.0f);
		CHECK(camera == PreviewCamera{});

		const CameraPlacement placement = PlacePreviewCamera(restingEye, camera);
		CHECK(placement.m_Eye.x == restingEye.x);
		CHECK(placement.m_Eye.y == restingEye.y);
		CHECK(placement.m_Eye.z == restingEye.z);
		CHECK(placement.m_Target.x == 0.0f);
		CHECK(placement.m_Target.y == 0.0f);
		CHECK(placement.m_Target.z == 0.0f);
	}
}

TEST_CASE("PreviewRestingViewsStay")
{
	const core::Vec3 sphereEye = PreviewRestingEye(MeshShape::SPHERE);
	CHECK(sphereEye.x == 0.0f);
	CHECK(sphereEye.y == 0.55f);
	CHECK(sphereEye.z == 2.7f);

	const core::Vec3 planeEye = PreviewRestingEye(MeshShape::PLANE);
	CHECK(planeEye.x == 0.0f);
	CHECK(planeEye.y == 1.5f);
	CHECK(planeEye.z == 2.3f);
}

TEST_CASE("PreviewPanMovesEyeAndTargetAlongTheCameraAxes")
{
	const core::Vec3 restingEye = PreviewRestingEye(MeshShape::PLANE);
	PreviewCamera camera;
	PanPreviewCamera(camera, DRAG_X, DRAG_Y);
	const CameraPlacement placement = PlacePreviewCamera(restingEye, camera);

	// The view direction and the distance are the resting ones: the camera moved, it did not turn.
	const core::Vec3 offset = placement.m_Eye - placement.m_Target;
	CHECK(IsNear(offset.x, restingEye.x));
	CHECK(IsNear(offset.y, restingEye.y));
	CHECK(IsNear(offset.z, restingEye.z));

	// Dragged right and down, the camera went left and up, inside its own picture plane.
	CHECK(IsNear(placement.m_Target.x, -DRAG_X * PREVIEW_PAN_PER_PIXEL));
	CHECK(placement.m_Target.y > 0.0f);
	CHECK(placement.m_Target.z < 0.0f);
	CHECK(IsNear(core::Dot(placement.m_Target, offset), 0.0f));
	CHECK(IsNear(core::Length(placement.m_Target), std::hypot(DRAG_X, DRAG_Y) * PREVIEW_PAN_PER_PIXEL));
}

TEST_CASE("PreviewTiltStopsShortOfVertical")
{
	for (const MeshShape shape : { MeshShape::SPHERE, MeshShape::PLANE })
	{
		CAPTURE(static_cast<u32>(shape));
		const core::Vec3 restingEye = PreviewRestingEye(shape);
		PreviewCamera camera;
		TiltPreviewCamera(camera, restingEye, FAR_DRAG);
		CHECK(IsNear(ElevationOfPlacement(PlacePreviewCamera(restingEye, camera)), CAMERA_ELEVATION_LIMIT));

		// One pixel back acts at once: nothing was stored past the limit.
		TiltPreviewCamera(camera, restingEye, -1.0f);
		CHECK
		(
			IsNear
			(
				ElevationOfPlacement(PlacePreviewCamera(restingEye, camera)),
				CAMERA_ELEVATION_LIMIT - CAMERA_RADIANS_PER_PIXEL
			)
		);

		TiltPreviewCamera(camera, restingEye, -FAR_DRAG);
		CHECK(IsNear(ElevationOfPlacement(PlacePreviewCamera(restingEye, camera)), -CAMERA_ELEVATION_LIMIT));
	}
}

TEST_CASE("PreviewPlacementLimitsTheWholeElevation")
{
	// A pitch inside the limit on its own, which on top of the plane's resting elevation would pass straight overhead.
	const core::Vec3 restingEye = PreviewRestingEye(MeshShape::PLANE);
	PreviewCamera camera;
	camera.m_Pitch = 1.2f;
	const CameraPlacement placement = PlacePreviewCamera(restingEye, camera);
	CHECK(placement.m_Eye.z > 0.0f);
	CHECK(IsNear(ElevationOfPlacement(placement), CAMERA_ELEVATION_LIMIT));
}

TEST_CASE("PreviewZoomStaysInItsRange")
{
	const core::Vec3 restingEye = PreviewRestingEye(MeshShape::SPHERE);
	PreviewCamera camera;
	ZoomPreviewCamera(camera, 1.0f);
	CHECK(camera.m_DistanceScale < 1.0f);
	CHECK
	(
		IsNear
		(
			core::Length(PlacePreviewCamera(restingEye, camera).m_Eye),
			core::Length(restingEye) * camera.m_DistanceScale
		)
	);

	ZoomPreviewCamera(camera, FAR_WHEEL);
	CHECK(camera.m_DistanceScale == PREVIEW_MIN_DISTANCE_SCALE);

	ZoomPreviewCamera(camera, -FAR_WHEEL);
	CHECK(camera.m_DistanceScale == PREVIEW_MAX_DISTANCE_SCALE);
}

TEST_CASE("ViewerOrbitFollowsTheDrag")
{
	ViewerOrbit orbit;
	DragViewerOrbit(orbit, 0.0f, 0.0f);
	ZoomViewerOrbit(orbit, 0.0f);
	CHECK(orbit.m_Yaw == VIEWER_START_YAW);
	CHECK(orbit.m_Pitch == VIEWER_START_PITCH);
	CHECK(orbit.m_DistanceScale == 1.0f);

	// Dragged right, the camera circles to the left; dragged down, it rises.
	DragViewerOrbit(orbit, DRAG_X, DRAG_Y);
	CHECK(IsNear(orbit.m_Yaw, VIEWER_START_YAW - DRAG_X * CAMERA_RADIANS_PER_PIXEL));
	CHECK(IsNear(orbit.m_Pitch, VIEWER_START_PITCH + DRAG_Y * CAMERA_RADIANS_PER_PIXEL));
}

TEST_CASE("ViewerOrbitStaysInItsRanges")
{
	ViewerOrbit orbit;
	DragViewerOrbit(orbit, 0.0f, FAR_DRAG);
	CHECK(orbit.m_Pitch == CAMERA_ELEVATION_LIMIT);

	DragViewerOrbit(orbit, 0.0f, -FAR_DRAG);
	CHECK(orbit.m_Pitch == -CAMERA_ELEVATION_LIMIT);

	ZoomViewerOrbit(orbit, FAR_WHEEL);
	CHECK(orbit.m_DistanceScale == VIEWER_MIN_DISTANCE_SCALE);

	ZoomViewerOrbit(orbit, -FAR_WHEEL);
	CHECK(orbit.m_DistanceScale == VIEWER_MAX_DISTANCE_SCALE);
}
