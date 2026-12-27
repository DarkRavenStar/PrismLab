// Source/Render/Tests/CameraControlsTests.cpp
// The preview and model viewer cameras under mouse input: the resting views, the pan, the elevation and distance limits.

#include <cmath>

#include "doctest/doctest.h"

#include "Render/CameraControls.h"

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
	f32 ElevationOfPlacement(const render::CameraPlacement& placement)
	{
		const core::Vec3 offset = placement.m_Eye - placement.m_Target;

		return std::atan2(offset.y, offset.z);
	}
} // namespace

TEST_CASE("PreviewCameraWithoutInputKeepsTheRestingViewBitForBit")
{
	for (const render::MeshShape shape : { render::MeshShape::SPHERE, render::MeshShape::PLANE })
	{
		CAPTURE(static_cast<u32>(shape));
		const core::Vec3 restingEye = render::PreviewRestingEye(shape);
		render::PreviewCamera camera;
		render::TiltPreviewCamera(camera, restingEye, 0.0f);
		render::ZoomPreviewCamera(camera, 0.0f);
		render::PanPreviewCamera(camera, 0.0f, 0.0f);
		CHECK(camera == render::PreviewCamera{});

		const render::CameraPlacement placement = render::PlacePreviewCamera(restingEye, camera);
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
	const core::Vec3 sphereEye = render::PreviewRestingEye(render::MeshShape::SPHERE);
	CHECK(sphereEye.x == 0.0f);
	CHECK(sphereEye.y == 0.55f);
	CHECK(sphereEye.z == 2.7f);

	const core::Vec3 planeEye = render::PreviewRestingEye(render::MeshShape::PLANE);
	CHECK(planeEye.x == 0.0f);
	CHECK(planeEye.y == 1.5f);
	CHECK(planeEye.z == 2.3f);
}

// The resting case of PlacePreviewCamera is a shortcut, so the general arithmetic is held to values worked out by hand:
// a distance scale multiplies the resting eye, and a pitch p turns the sphere's eye (0, 0.55, 2.7) in its vertical plane
// into (0, 0.55 cos p + 2.7 sin p, 2.7 cos p - 0.55 sin p).
TEST_CASE("PreviewPlacementMatchesHandWorkedViews")
{
	render::PreviewCamera farther;
	farther.m_DistanceScale = 2.0f;
	const render::CameraPlacement sphere =
		render::PlacePreviewCamera(render::PreviewRestingEye(render::MeshShape::SPHERE), farther);

	CHECK(IsNear(sphere.m_Eye.x, 0.0f));
	CHECK(IsNear(sphere.m_Eye.y, 1.1f));
	CHECK(IsNear(sphere.m_Eye.z, 5.4f));
	CHECK(IsNear(sphere.m_Target.x, 0.0f));
	CHECK(IsNear(sphere.m_Target.y, 0.0f));
	CHECK(IsNear(sphere.m_Target.z, 0.0f));

	const render::CameraPlacement plane =
		render::PlacePreviewCamera(render::PreviewRestingEye(render::MeshShape::PLANE), farther);

	CHECK(IsNear(plane.m_Eye.x, 0.0f));
	CHECK(IsNear(plane.m_Eye.y, 3.0f));
	CHECK(IsNear(plane.m_Eye.z, 4.6f));

	render::PreviewCamera tilted;
	tilted.m_Pitch = 0.5f;
	const render::CameraPlacement raised =
		render::PlacePreviewCamera(render::PreviewRestingEye(render::MeshShape::SPHERE), tilted);

	CHECK(IsNear(raised.m_Eye.x, 0.0f));
	CHECK(IsNear(raised.m_Eye.y, 1.7771194f));
	CHECK(IsNear(raised.m_Eye.z, 2.1057889f));
}

TEST_CASE("PreviewPanMovesEyeAndTargetAlongTheCameraAxes")
{
	const core::Vec3 restingEye = render::PreviewRestingEye(render::MeshShape::PLANE);
	render::PreviewCamera camera;
	render::PanPreviewCamera(camera, DRAG_X, DRAG_Y);
	const render::CameraPlacement placement = render::PlacePreviewCamera(restingEye, camera);

	// The view direction and the distance are the resting ones: the camera moved, it did not turn.
	const core::Vec3 offset = placement.m_Eye - placement.m_Target;
	CHECK(IsNear(offset.x, restingEye.x));
	CHECK(IsNear(offset.y, restingEye.y));
	CHECK(IsNear(offset.z, restingEye.z));

	// Dragged right and down, the camera went left and up, inside its own picture plane.
	CHECK(IsNear(placement.m_Target.x, -DRAG_X * render::PREVIEW_PAN_PER_PIXEL));
	CHECK(placement.m_Target.y > 0.0f);
	CHECK(placement.m_Target.z < 0.0f);
	CHECK(IsNear(core::Dot(placement.m_Target, offset), 0.0f));
	CHECK(IsNear(core::Length(placement.m_Target), std::hypot(DRAG_X, DRAG_Y) * render::PREVIEW_PAN_PER_PIXEL));
}

TEST_CASE("PreviewPanStopsAtItsLimit")
{
	render::PreviewCamera camera;
	render::PanPreviewCamera(camera, FAR_DRAG, FAR_DRAG);
	CHECK(camera.m_PanRight == -render::PREVIEW_PAN_LIMIT);
	CHECK(camera.m_PanUp == render::PREVIEW_PAN_LIMIT);

	// One pixel back acts at once: nothing was stored past the limit.
	render::PanPreviewCamera(camera, -1.0f, -1.0f);
	CHECK(IsNear(camera.m_PanRight, -render::PREVIEW_PAN_LIMIT + render::PREVIEW_PAN_PER_PIXEL));
	CHECK(IsNear(camera.m_PanUp, render::PREVIEW_PAN_LIMIT - render::PREVIEW_PAN_PER_PIXEL));

	render::PanPreviewCamera(camera, -FAR_DRAG, -FAR_DRAG);
	CHECK(camera.m_PanRight == render::PREVIEW_PAN_LIMIT);
	CHECK(camera.m_PanUp == -render::PREVIEW_PAN_LIMIT);
}

TEST_CASE("PreviewTiltStopsShortOfVertical")
{
	for (const render::MeshShape shape : { render::MeshShape::SPHERE, render::MeshShape::PLANE })
	{
		CAPTURE(static_cast<u32>(shape));
		const core::Vec3 restingEye = render::PreviewRestingEye(shape);
		render::PreviewCamera camera;
		render::TiltPreviewCamera(camera, restingEye, FAR_DRAG);
		CHECK(IsNear(ElevationOfPlacement(render::PlacePreviewCamera(restingEye, camera)), render::CAMERA_ELEVATION_LIMIT));

		// One pixel back acts at once: nothing was stored past the limit.
		render::TiltPreviewCamera(camera, restingEye, -1.0f);
		CHECK(IsNear
		(
			ElevationOfPlacement(render::PlacePreviewCamera(restingEye, camera)),
			render::CAMERA_ELEVATION_LIMIT - render::CAMERA_RADIANS_PER_PIXEL
		));

		render::TiltPreviewCamera(camera, restingEye, -FAR_DRAG);
		CHECK(IsNear(ElevationOfPlacement(render::PlacePreviewCamera(restingEye, camera)), -render::CAMERA_ELEVATION_LIMIT));
	}
}

TEST_CASE("PreviewPlacementLimitsTheWholeElevation")
{
	// A pitch inside the limit on its own, which on top of the plane's resting elevation would pass straight overhead.
	const core::Vec3 restingEye = render::PreviewRestingEye(render::MeshShape::PLANE);
	render::PreviewCamera camera;
	camera.m_Pitch = 1.2f;
	const render::CameraPlacement placement = render::PlacePreviewCamera(restingEye, camera);
	CHECK(placement.m_Eye.z > 0.0f);
	CHECK(IsNear(ElevationOfPlacement(placement), render::CAMERA_ELEVATION_LIMIT));
}

TEST_CASE("PreviewZoomStaysInItsRange")
{
	const core::Vec3 restingEye = render::PreviewRestingEye(render::MeshShape::SPHERE);
	render::PreviewCamera camera;
	render::ZoomPreviewCamera(camera, 1.0f);
	CHECK(camera.m_DistanceScale < 1.0f);
	CHECK(IsNear
	(
		core::Length(render::PlacePreviewCamera(restingEye, camera).m_Eye),
		core::Length(restingEye) * camera.m_DistanceScale
	));

	render::ZoomPreviewCamera(camera, FAR_WHEEL);
	CHECK(camera.m_DistanceScale == render::PREVIEW_MIN_DISTANCE_SCALE);

	render::ZoomPreviewCamera(camera, -FAR_WHEEL);
	CHECK(camera.m_DistanceScale == render::PREVIEW_MAX_DISTANCE_SCALE);
}

TEST_CASE("ViewerOrbitFollowsTheDrag")
{
	render::ViewerOrbit orbit;
	render::DragViewerOrbit(orbit, 0.0f, 0.0f);
	render::ZoomViewerOrbit(orbit, 0.0f);
	CHECK(orbit.m_Yaw == render::VIEWER_START_YAW);
	CHECK(orbit.m_Pitch == render::VIEWER_START_PITCH);
	CHECK(orbit.m_DistanceScale == 1.0f);

	// Dragged right, the camera circles to the left; dragged down, it rises.
	render::DragViewerOrbit(orbit, DRAG_X, DRAG_Y);
	CHECK(IsNear(orbit.m_Yaw, render::VIEWER_START_YAW - DRAG_X * render::CAMERA_RADIANS_PER_PIXEL));
	CHECK(IsNear(orbit.m_Pitch, render::VIEWER_START_PITCH + DRAG_Y * render::CAMERA_RADIANS_PER_PIXEL));
}

// One large turn, as the first frame adds it after the picture was hidden for hours, then the small turns of normal frames.
TEST_CASE("AnAngleTurnsByItsStepHoweverFarItHasTurned")
{
	constexpr f32 HIDDEN_NIGHT = 65536.0f; // radians
	constexpr f32 STEP = 0.0035f; // one frame at 144 Hz
	constexpr u32 STEP_COUNT = 100;
	const f32 start = render::TurnAngle(render::VIEWER_START_YAW, HIDDEN_NIGHT);
	CHECK(std::fabs(start) <= core::PI);
	f32 angle = start;

	for (u32 i = 0; i < STEP_COUNT; ++i)
	{
		angle = render::TurnAngle(angle, STEP);
	}

	const f32 error = std::remainder(angle - start - STEP * static_cast<f32>(STEP_COUNT), 2.0f * core::PI);
	CHECK(std::fabs(error) < STEP * 0.1f);
	CHECK(render::TurnAngle(render::VIEWER_START_YAW, 0.0f) == render::VIEWER_START_YAW);
}

TEST_CASE("ViewerOrbitStaysInItsRanges")
{
	render::ViewerOrbit orbit;
	render::DragViewerOrbit(orbit, 0.0f, FAR_DRAG);
	CHECK(orbit.m_Pitch == render::CAMERA_ELEVATION_LIMIT);

	render::DragViewerOrbit(orbit, 0.0f, -FAR_DRAG);
	CHECK(orbit.m_Pitch == -render::CAMERA_ELEVATION_LIMIT);

	render::ZoomViewerOrbit(orbit, FAR_WHEEL);
	CHECK(orbit.m_DistanceScale == render::VIEWER_MIN_DISTANCE_SCALE);

	render::ZoomViewerOrbit(orbit, -FAR_WHEEL);
	CHECK(orbit.m_DistanceScale == render::VIEWER_MAX_DISTANCE_SCALE);
}
