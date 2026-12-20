// Source/Reflect/Tests/ReflectTestTypes.h
// Tagged types for the reflection tests: nested structs, enums, fixed arrays, std::array, vectors (of structs too),
// strings, namespaces, attributes, skip and transient members.

#pragma once

#include <array>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace reflect_test
{
	META_ENUM()
	enum class Channel : u8
	{
		RED,
		GREEN,
		BLUE = 7,
	};

	META_ENUM()
	enum class Offset : i16
	{
		BACK = -3,
		NONE = 0,
		FORWARD = 300,
	};

	META_STRUCT()

	struct Vec3
	{
		f32 x = 0.0f;
		f32 y = 0.0f;
		f32 z = 0.0f;
	};

	namespace scene
	{
		META_STRUCT(component, category = "Scene")

		struct Transform
		{
			META_PROPERTY(ui.drag, min = 0.01f)
			f32 m_Scale = 1.0f;
			Vec3 m_Position{}; // resolved from reflect_test::scene outwards: reflect_test::Vec3
			std::array<Vec3, 2> m_Bounds{};
			Channel m_Channel = Channel::RED;
			Offset m_Offset = Offset::NONE;

			META_PROPERTY(transient)
			u32 m_CacheKey = 0;

			META_PROPERTY(skip)
			void* m_UserData = nullptr;
		};

		META_STRUCT()

		struct Node
		{
			std::string m_Name;
			Transform m_Transform{};
			u8 m_Weights[4] = { 0, 0, 0, 0 };
			std::vector<i32> m_Ids;
			std::vector<Vec3> m_Points;
			std::vector<Channel> m_Channels;
			bool m_IsVisible = true;
			i64 m_LargeSigned = 0;
			u64 m_LargeUnsigned = 0;
			f64 m_Precise = 0.0;
			i8 m_SmallSigned = 0;
			u16 m_SmallUnsigned = 0;
		};

		META_STRUCT(stats)

		struct PlotProbe
		{
			META_PROPERTY(plot)
			u32 m_Count = 0;

			META_PROPERTY(plot)
			f32 m_Milliseconds = 0.0f;

			META_PROPERTY(plot)
			bool m_IsBusy = false;
			u32 m_NotPlotted = 5;

			META_PROPERTY(plot) // tagged, but text is no series
			std::string m_Label;
		};

		// The integer widths no other type here has as a plain member (command-line flags set plain members only).
		META_STRUCT()

		struct NarrowNumbers
		{
			i16 m_Medium = 0;
			u8 m_Tiny = 0;
		};

		META_STRUCT()

		struct Scene
		{
			std::vector<Node> m_Nodes;
			int m_Version = 1; // spelled `int`: resolved through the builtin aliases
		};
	} // namespace scene
} // namespace reflect_test
