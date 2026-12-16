#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Portal::DoorClip
{
	// The depth plane and the four aperture edges belong to different semantics.
	struct alignas(16) Region
	{
		std::array<float, 4> depth{};
		std::array<std::array<float, 4>, 4> sides{};
	};
	struct alignas(16) Uniforms
	{
		std::uint32_t count{};
		std::array<std::uint32_t, 3> reserved{};
		std::array<Region, 5> regions{};
	};
	static_assert(sizeof(Region) == 80 && offsetof(Uniforms, regions) == 16 && sizeof(Uniforms) == 416);

	// One key per occupied register lane group, in hardware order.
	struct Channel
	{
		UINT firstLane;
		UINT width;
		D3D_REGISTER_COMPONENT_TYPE scalar;
		std::string semantic;
		UINT ordinal;
		bool position;
		auto operator<=>(const Channel&) const = default;
	};
	using Layout = std::vector<Channel>;
	using Reflect = decltype(&D3DReflect);
	struct Program
	{
		Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
		std::string failure;
		unsigned trials{};
	};
	std::optional<Layout> Describe(Reflect, const void*, std::size_t);
	Program Generate(const Layout&, Reflect, decltype(&D3DCompile));
	bool Upload(ID3D11DeviceContext*, const Uniforms&, Microsoft::WRL::ComPtr<ID3D11Buffer>&);
}
