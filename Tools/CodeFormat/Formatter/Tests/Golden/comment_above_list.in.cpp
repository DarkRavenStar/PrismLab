struct Light
{
	core::Vec3 m_Direction =
	{ 0.0f,
	  -1.0f,
	  0.0f }; // the way the light travels (glTF: local -Z of the node), a long explanation
	core::Vec3 m_Short = { 0.0f, 1.0f, 0.0f }; // short
	Config m_Named =
	{
		.m_A = 1,
		.m_B = 2,
	}; // designated lists are expanded by another pass and stay as they are, whatever the comment
	Grid m_Grid = { { 1, 2 }, { 3, 4 } }; // nested lists stay as well, however long this comment is, as it is
};

struct Reflected
{
	META_PROPERTY(skip)
	core::Vec3 m_Direction = { 0.0f, -1.0f, 0.0f }; // the way the light travels (glTF: local -Z of the node)
	META_PROPERTY(skip)
	core::Vec3 m_Position = { 0.0f, 1.0f, 0.0f };
};
