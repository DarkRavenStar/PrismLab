struct Light
{
	META_PROPERTY(tooltip = "Render the shadow map")
	bool m_IsEnabled = true;

	META_PROPERTY(min = 64, max = 8192, tooltip = "Shadow map size in texels")
	u32 m_Resolution = 2048;

	// Skipped on purpose: not reflected yet.
	META_PROPERTY(skip)
	core::Vec3 m_Position;

	META_PROPERTY(
		ui.drag,
		min = 0.0f,
		max = 8.0f
	)
	f32 m_Bias = 2.0f; // trailing comment

	META_PROPERTY(skip)
	f32 m_Last = 0.0f;

	META_PROPERTY(skip)
	f32 m_AlreadySeparated = 0.0f;
};

struct Second
{
	// The first pair of a struct stays where it is.
	META_PROPERTY(skip)
	int m_A = 0;
};
