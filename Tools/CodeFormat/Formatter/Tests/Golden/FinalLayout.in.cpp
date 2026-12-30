void Calls(File& file, const Link& link)
{
	file.m_Links.push_back({
		.m_FromNode = link.m_FromNode,
		.m_ToNode = link.m_ToNode });
	Short(file, { .m_A = 1 });
	Run([&]
	{
		Step();
	});
	return RecordOneField(
			   history,
			   target
		   ) > 0;
}

void Lists()
{
	Add(
		first,
		{ .m_Name = "Forward",
		  .m_Size = 4 }
	);
	const int plain[] = { 1, 2,
		3, 4 };
}

void Fields()
{
	Command command =
	{
		.m_Tooltip =
		"Undo the last step.",
		.m_Long = "First half "
			"second half",
	};
}

void Ternaries()
{
	frame.m_Buffer = frame.m_IsBindless
		? Import(frame, "Constants")
								: Buffer{};
	const int value = isFirst ? 1
							  : 2;
}

bool Conditions()
{
	if (slot == BASE || slot == EMISSIVE ||
		slot == SHEEN)
	{
		return true;
	}

	return isReady &&
		   (isShown || isNew ||
			isMoved);
}

void Comments()
{
	SetHandler(
		{
			.m_Read = [](Destination destination)
			{
						// a comment that clang-format left behind
				Append(destination);
			},
		}
	);
}

float4 PSMain(VertexOutput input)
	: SV_Target0
{
	return Shade(input);
}

float4 PSBranch(VertexOutput input)
	: SV_Target0
{
	if (input.isLit)
	{
		return Shade(input);
	}
	else
	{
		return Flat(input);
	}
}

float4 PSMacro(VertexOutput input)
	: SV_Target0
{
	SHADE_BODY(input)
}

void Directives()
{
	Limits limits =
	{
		.m_Count =
#if SMALL
			1,
#else
			2,
#endif
	};
	const int value = isFirst
		? 1
		:
#if SMALL
		2;
#else
		3;
#endif
}
