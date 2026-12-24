void F()
{
	const Foo a =
	{
		x,
		y,
	};
	const ImVec2 b
	{
		viewport->WorkPos.x + 1.0f,
		viewport->WorkPos.y + 2.0f,
	};
	return
	{
		p,
		q,
	};
	g(1,
	{
		a,
		b,
	});
	h(
	{
		a,
		b,
	});
	T w = { .a = 1, .b = 2 };
	T c =
	{ x, // comment
		y };
	T d =
	{
		x,
		y,
	};
	T e = { 1, 2, 3 };
	if (a == b)
	{
		x = 1;
	}
	auto l = [](int i)
	{
		return i;
	};
}
struct S
{
	S()
		: m_A
		{
			1,
			2,
		}
	{
	}
};
