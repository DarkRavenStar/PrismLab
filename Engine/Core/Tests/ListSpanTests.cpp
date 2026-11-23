// Engine/Core/Tests/ListSpanTests.cpp
// ListSpan<T>: braced list argument, C array, std::span and std::vector conversions.
#include <vector>

#include "doctest/doctest.h"

#include "Core/ListSpan.h"

using namespace core;

namespace
{
int Sum(ListSpan<int> values)
{
    int total = 0;
    for (int value : values)
    {
        total += value;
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
    std::vector<int> numbers{ 1, 1, 1, 1 };
    CHECK(Sum(std::span<const int>(numbers)) == 4);
    ListSpan<int> span = std::span<const int>(array);
    CHECK((span.m_Count == 2 && span[1] == 5 && !span.IsEmpty()));
}
