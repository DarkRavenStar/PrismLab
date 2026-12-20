// Source/Render/Tests/ShaderBlobTests.cpp
// Host-free tests of the shader blob reader (ShaderBlobs.h): only the file of the backend's format is read. The files
// are short made-up bytes in a folder of the system's temporary directory; no device is created.

#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "doctest/doctest.h"

#include "Render/Device.h"
#include "Render/ShaderBlobs.h"

namespace
{
	bool WriteBytes(const std::filesystem::path& path, const std::vector<u8>& bytes)
	{
		std::FILE* file = std::fopen(path.string().c_str(), "wb");

		if (file == nullptr)
		{
			return false;
		}

		const bool isWritten = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();

		return std::fclose(file) == 0 && isWritten;
	}

	constexpr int DIRECTORY_NAME_ATTEMPTS = 16; // random names tried before the test gives up

	// A folder this call created in the system's temporary directory, so two runs at once, or a folder somebody else made,
	// are left alone. A name that is taken is replaced by a new one; empty when no attempt created a folder.
	std::filesystem::path CreateOwnTemporaryDirectory()
	{
		std::random_device entropy;

		for (int attempt = 0; attempt < DIRECTORY_NAME_ATTEMPTS; ++attempt)
		{
			const std::filesystem::path directory =
				std::filesystem::temp_directory_path() / ("prismlab_shader_blob_test_" + std::to_string(entropy()));

			std::error_code error;

			if (std::filesystem::create_directory(directory, error))
			{
				return directory;
			}
		}

		return {};
	}
} // namespace

TEST_CASE("ShaderBlobsReadOnlyTheFormatOfTheBackend")
{
	const std::filesystem::path directory = CreateOwnTemporaryDirectory();
	REQUIRE(!directory.empty());
	std::error_code ignored;
	const std::vector<u8> spirvBytes = { 1, 2, 3, 4 };
	const std::vector<u8> dxilBytes = { 5, 6 };
	REQUIRE(WriteBytes(directory / "Both.Entry.spv", spirvBytes));
	REQUIRE(WriteBytes(directory / "Both.Entry.dxil", dxilBytes));
	REQUIRE(WriteBytes(directory / "SPIRVOnly.Entry.spv", spirvBytes));
	const std::string folder = directory.string();

	// What the vectors held before is gone, also in the one that gets no file.
	std::vector<u8> spirv = { 9 };
	std::vector<u8> dxil = { 9 };
	CHECK(render::ReadShaderBlobForBackend(folder.c_str(), "Both", "Entry", true, spirv, dxil));
	CHECK(spirv == spirvBytes);
	CHECK(dxil.empty());
	CHECK(render::ReadShaderBlobForBackend(folder.c_str(), "Both", "Entry", false, spirv, dxil));
	CHECK(spirv.empty());
	CHECK(dxil == dxilBytes);

	// Only the needed file has to exist.
	CHECK(render::ReadShaderBlobForBackend(folder.c_str(), "SPIRVOnly", "Entry", true, spirv, dxil));
	CHECK(spirv == spirvBytes);
	CHECK(!render::ReadShaderBlobForBackend(folder.c_str(), "SPIRVOnly", "Entry", false, spirv, dxil));
	CHECK((spirv.empty() && dxil.empty()));
	std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("ShaderFormatFollowsTheBackendAndItsDriver")
{
	render::Device device;
	device.m_Backend = render::DeviceBackend::VULKAN;
	CHECK(render::UsesSPIRVShaders(device));
	device.m_Backend = render::DeviceBackend::SDL_GPU;
	std::snprintf(device.m_Capabilities.m_Driver, sizeof device.m_Capabilities.m_Driver, "%s", "vulkan");

	CHECK(render::UsesSPIRVShaders(device));
	std::snprintf(device.m_Capabilities.m_Driver, sizeof device.m_Capabilities.m_Driver, "%s", "direct3d12");

	CHECK(!render::UsesSPIRVShaders(device));
}

TEST_CASE("AGeneratedShaderNeedsSPIRVOrDXIL")
{
	render::Device device;
	device.m_Backend = render::DeviceBackend::VULKAN;
	CHECK(render::TakesGeneratedShaders(device));

	device.m_Backend = render::DeviceBackend::SDL_GPU;
	std::snprintf(device.m_Capabilities.m_Driver, sizeof device.m_Capabilities.m_Driver, "%s", "metal");
	CHECK(!render::TakesGeneratedShaders(device)); // a driver that takes neither is refused

	device.m_Capabilities.m_SupportsDxil = true;
	std::snprintf(device.m_Capabilities.m_Driver, sizeof device.m_Capabilities.m_Driver, "%s", "direct3d12");
	CHECK(render::TakesGeneratedShaders(device));
}
