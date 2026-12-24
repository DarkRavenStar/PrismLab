int Plain(int x)
{
	return x;
}

int Two(int x)
{
	x += 1;

	return x;
}

int Commented(int x)
{
	x += 1;

	// The answer.
	return x;
}

int Separated(int x)
{
	x += 1;

	return x;
}

int Early(int x)
{
	if (x < 0)
	{
		Log(x);

		return -1;
	}
	switch (x)
	{
	case 0:
		return 0;
	default:
		x += 2;

		return x;
	}
}

int Middle(int x)
{
	x += 1;
	return x;
	x += 2;
}

auto lambda = [](int x)
{
	return x;
};

int Braceless(int x)
{
	if (x) return 1;

	return 2;
}

int Value()
{
	const int a = 1;

	return Compute(a, [&](int y) { return y + a; });
}
