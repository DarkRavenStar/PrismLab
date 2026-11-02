// engine/core/tests/list_span_tests.cpp
// ListSpan<T>: braced list argument, C array, std::span and std::vector conversions.
#include <vector>

#include <core/list_span.h>
#include <doctest/doctest.h>

using namespace core;

namespace
{
int Sum(ListSpan<int> values)
{
    int total = 0;
    for (int v : values)
    {
        total += v;
    }
    return total;
}
}  // namespace

TEST_CASE("ListSpanTakesBracedList")
{
    CHECK(Sum({ 1, 2, 3 }) == 6);
    CHECK(Sum({}) == 0);
}

TEST_CASE("ListSpanTakesArraysAndSpans")
{
    const int array[] = { 4, 5 };
    CHECK(Sum(array) == 9);
    std::vector<int> vec{ 1, 1, 1, 1 };
    CHECK(Sum(std::span<const int>(vec)) == 4);
    ListSpan<int> span = std::span<const int>(array);
    CHECK((span.count == 2 && span[1] == 5 && !span.Empty()));
}
