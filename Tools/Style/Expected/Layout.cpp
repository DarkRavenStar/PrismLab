// Examples/Layout.cpp -- golden input covering tab indentation, braces, enums, struct fields, constructor initializers, empty bodies, column limit, pointers, long calls, long operator chains, requires clauses, extern "C", brace spacing and includes.
#include "layout.h"

#include <cstdint>
#include <vector>

#include <windows.h>

#include "Render/Device.h"

namespace ex
{
	struct Arena
	{
		std::uint8_t* base = nullptr;
		std::uint32_t capacity = 0;
		std::uint32_t used = 0;
	};

	enum class Filter : std::uint8_t
	{
		Nearest,
		Linear,
	};

	class Span
	{
	public:
		Span(int* first, int* last)
			: m_Begin(first)
			, m_End(last)
			, m_Count(0)
		{}

		int Size() const
		{
			return m_Count;
		}

	private:
		int* m_Begin;
		int* m_End;
		int m_Count;
	};

	int Sign(int value)
	{
		if (value > 0)
		{
			return 1;
		}
		else if (value < 0)
		{
			return -1;
		}
		for (int i = 0; i < 3; ++i)
		{
			value += i;
		}
		while (value > 100)
		{
			value /= 2;
		}
		return 0;
	}

	void CreateResources(Device& device)
	{
		Texture shadowMap = createTexture(
			device,
			{
				.debugName = "ShadowMap",
				.width = 2048,
				.height = 2048,
				.filter = Filter::Nearest,
				.renderTarget = true,
			}
		);
		Buffer b = createBuffer(device, { .debugName = "V", .data = { 1, 2, 3 } });
		int values[] = { 1, 2, 3 };
		auto fn = [&](int x)
		{
			return x + 1;
		};
		const int result =
			SomeVeryLongFunctionName(firstArgumentValue, secondArgumentValue, thirdArgumentValue, fourthArgument);
	}

	extern "C"
	{
		int ShowcaseVersion(void);
	}

	template <typename T>
		requires std::integral<T>
	T Twice(T value)
	{
		return value * 2;
	}

	bool LongCondition(int argument)
	{
		const bool isReady = true;
		if (isReady && argument != 1000 && argument != 2000 && argument != 3000 && argument != 4000 && argument != 5000 &&
			argument != 6000)
		{
			return true;
		}
		return false;
	}

	int LongSum(int value)
	{
		return value + 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9 + 10 + 11 + 12 + 13 + 14 + 15 + 16 + 17 + 18 + 19 + 20 + 21 + 22 + 23;
	}

	struct Empty
	{};
} // namespace ex
