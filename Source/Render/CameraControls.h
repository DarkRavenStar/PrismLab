// Source/Render/CameraControls.h
// Mouse control of the material preview camera (tilt, zoom, pan) and of the model viewer camera (orbit, zoom). Each camera is
// a few plain values changed by free functions.
//
// Input:
//   - The functions take a drag in pixels. Right and down are positive, and what is under the pointer follows it.
//   - Or they take wheel notches. Positive = away from the user, which zooms in.
//   - No window, GPU or UI library.
//
// USE:
//   render::PreviewCamera camera; // the resting view
//   const core::Vec3 restingEye = render::PreviewRestingEye(shape);
//   render::TiltPreviewCamera(camera, restingEye, dragY);
//   render::ZoomPreviewCamera(camera, wheelNotches);
//   render::PanPreviewCamera(camera, dragX, dragY);
//   const render::CameraPlacement placement = render::PlacePreviewCamera(restingEye, camera);

#pragma once

#include "Mesh.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	// Radians above or below the horizon where both cameras stop: short of a vertical view, which has no "up".
	inline constexpr f32 CAMERA_ELEVATION_LIMIT = 1.45f;
	inline constexpr f32 CAMERA_RADIANS_PER_PIXEL = 0.01f; // orbit and tilt per pixel of drag
	// one wheel notch changes the distance by the factor e^this
	inline constexpr f32 CAMERA_ZOOM_PER_NOTCH = 0.12f;
	// closest preview camera, as a multiple of the resting distance
	inline constexpr f32 PREVIEW_MIN_DISTANCE_SCALE = 0.5f;
	// farthest preview camera, as a multiple of the resting distance
	inline constexpr f32 PREVIEW_MAX_DISTANCE_SCALE = 2.0f;
	// World units the preview view moves per pixel of drag at the resting distance; it grows and shrinks with the distance.
	inline constexpr f32 PREVIEW_PAN_PER_PIXEL = 0.003f;
	// World units the preview view moves from the resting one along each of its pan axes at most: panned this far along
	// both, part of the preview sphere (radius 0.5) is still in a square picture at every distance.
	inline constexpr f32 PREVIEW_PAN_LIMIT = 0.6f;
	// closest viewer camera: still outside the model's bounding sphere
	inline constexpr f32 VIEWER_MIN_DISTANCE_SCALE = 0.5f;
	// farthest viewer camera, as a multiple of the fitting distance
	inline constexpr f32 VIEWER_MAX_DISTANCE_SCALE = 3.0f;
	// radians around +Y of the model viewer's first view
	inline constexpr f32 VIEWER_START_YAW = 0.6f;
	// radians above the horizon of the model viewer's first view
	inline constexpr f32 VIEWER_START_PITCH = 0.25f;

	// The preview camera as offsets from the resting view of the shape; the default is exactly that view.
	struct PreviewCamera
	{
		f32 m_Pitch = 0.0f; // radians added to the resting elevation
		f32 m_DistanceScale = 1.0f; // multiple of the resting distance
		f32 m_PanRight = 0.0f; // world units the view is moved along the camera's right direction
		f32 m_PanUp = 0.0f; // world units the view is moved along the camera's up direction

		friend bool operator==(const PreviewCamera&, const PreviewCamera&) = default;
	};

	// Where a camera stands and the point it looks at.
	struct CameraPlacement
	{
		core::Vec3 m_Eye;
		core::Vec3 m_Target;
	};

	// The model viewer camera: it circles the model's centre (ViewerCamera, ModelViewer.h).
	struct ViewerOrbit
	{
		f32 m_Yaw = VIEWER_START_YAW; // radians around +Y
		f32 m_Pitch = VIEWER_START_PITCH; // radians above the horizon
		f32 m_DistanceScale = 1.0f; // multiple of the distance that fits the model
	};

	// The eye of the preview's resting view, which looks at the origin: in front of the shape (x = 0), and higher for the
	// plane, which is seen at an angle.
	core::Vec3 PreviewRestingEye(MeshShape shape);

	// A vertical drag tilts the view; the elevation (resting plus pitch) stays inside CAMERA_ELEVATION_LIMIT.
	void TiltPreviewCamera(PreviewCamera& camera, core::Vec3 restingEye, f32 dragY);

	// Clamps the distance scale to PREVIEW_MIN_DISTANCE_SCALE through PREVIEW_MAX_DISTANCE_SCALE.
	void ZoomPreviewCamera(PreviewCamera& camera, f32 wheelNotches);

	// Each pan axis stays inside PREVIEW_PAN_LIMIT.
	void PanPreviewCamera(PreviewCamera& camera, f32 dragX, f32 dragY);

	// The pan moves eye and target together. A default camera gives `restingEye` and the origin, bit for bit.
	CameraPlacement PlacePreviewCamera(core::Vec3 restingEye, const PreviewCamera& camera);

	// The angle after a turn, in [-pi, pi]. An f32 angle that only grows gets too coarse for the small turn of one frame.
	[[nodiscard]] f32 TurnAngle(f32 angle, f32 radians);

	// A drag circles the model: horizontally around the up axis, vertically up to CAMERA_ELEVATION_LIMIT.
	void DragViewerOrbit(ViewerOrbit& orbit, f32 dragX, f32 dragY);

	// Clamps the distance scale to VIEWER_MIN_DISTANCE_SCALE through VIEWER_MAX_DISTANCE_SCALE.
	void ZoomViewerOrbit(ViewerOrbit& orbit, f32 wheelNotches);
} // namespace render
