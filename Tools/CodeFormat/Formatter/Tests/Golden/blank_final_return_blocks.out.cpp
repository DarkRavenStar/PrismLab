int AfterBlock(int x)
{
	if (x < 0)
	{
		x = 0;
	}

	return x;
}

int AfterStatement(int x)
{
	x += 1;

	return x;
}
