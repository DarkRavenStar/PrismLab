// layout_colours.cpp - manual colour check for the own-line layouts (Docs/CodeFormat/MANUAL_TEST.md): each pair must look the same.
#include <array>
#include <functional>
#include <tuple>
#include <vector>

// One line: the reference colours.
int CallDefaultLambdaA(int value, const std::function<int(int)>& callback);
using LongTupleA = std::tuple<std::array<int, 4>, std::pair<int, int>, std::vector<int>>;

// Own-line '(' of a declaration and '<' of a template argument list.
int CallDefaultLambdaB
(
	int value,
	const std::function<int(int)>& callback =
	[](int input)
	{
		return input + 1;
	}
);

using LongTupleB =
	std::tuple
	<
		std::array<int, 4>,
		std::pair<int, int>,
		std::vector<int>
	>;

void Use(std::vector<float>& sorted)
{
	// Own-line '(' of a call.
	std::sort
	(
		sorted.begin(),
		sorted.end()
	);
}
