void Statements(int x)
{
	x += 1;

	if (x)
	{
		Log(x);
	}
	x += 2;

	for (int i = 0; i < x; ++i)
	{
		Log(i);
	}
	x += 3;

	while (x > 0)
	{
		--x;
	}
	x += 4;

	switch (x)
	{
	case 1:
		if (x)
		{
			Log(x);
		}
		break;
	default:
		break;
	}
	x += 5;

	try
	{
		Log(x);
	}
	catch (...)
	{
	}
	x += 6;

	do
	{
		--x;
	} while (x > 0);
}

void Comments(int x)
{
	x += 1;

	// Only positive values.
	if (x > 0)
	{
		Log(x);
	}
	x += 2; // trailing comment stays with its statement

	if (x > 1)
	{
		Log(x);
	}
}

void First(int x)
{
	if (x)
	{
		for (int i = 0; i < x; ++i)
		{
			Log(i);
		}
	}
}

void ElseIf(int x)
{
	if (x == 1)
	{
		Log(1);
	}
	else if (x == 2)
	{
		Log(2);
	}
	else
		if (x == 3)
		{
			Log(3);
		}
	do
		--x;
	while (x > 0);
}

void Separated(int x)
{
	x += 1;

	if (x)
	{
		Log(x);
	}
	x += 2;

	// Already apart.
	while (x)
	{
		--x;
	}
}

void Preprocessor(int x)
{
	x += 1;
#if DEBUG
	if (x)
	{
		Log(x);
	}
#endif
	const char* s = "x; if (x)";
	/* x; if (x) */
	Log(s);
}

#define CHECK(x) \
	Log(x);      \
	if (x)       \
	{            \
	}
