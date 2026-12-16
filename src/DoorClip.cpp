#include "DoorClip.h"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cstring>

namespace Portal::DoorClip
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		enum class View { Vertex, Input, Output };

		std::optional<Layout> Inspect(Reflect query, const void* data, std::size_t size, View view)
		{
			if (!data || !query || !size) return {};
			ComPtr<ID3D11ShaderReflection> api;
			if (FAILED(query(data, size, IID_PPV_ARGS(api.GetAddressOf()))) || !api) return {};
			D3D11_SHADER_DESC stage{};
			if (FAILED(api->GetDesc(&stage))) return {};
			const auto category = static_cast<D3D11_SHADER_VERSION_TYPE>(D3D11_SHVER_GET_TYPE(stage.Version));
			if (category != (view == View::Vertex ? D3D11_SHVER_VERTEX_SHADER : D3D11_SHVER_GEOMETRY_SHADER)) return {};

			const bool input = view == View::Input;
			auto read = input ? &ID3D11ShaderReflection::GetInputParameterDesc :
			                    &ID3D11ShaderReflection::GetOutputParameterDesc;
			UINT left = input ? stage.InputParameters : stage.OutputParameters;
			std::array<unsigned, 32> occupied{};
			Layout layout;
			unsigned clipping = 0;
			bool located = false;
			while (left) {
				D3D11_SIGNATURE_PARAMETER_DESC field{};
				if (FAILED((api.Get()->*read)(--left, &field)) || field.Stream || !field.SemanticName) return {};
				if (field.SystemValueType == D3D_NAME_CLIP_DISTANCE && view == View::Output) {
					if (field.SemanticIndex > 1 || field.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32 ||
						field.Mask != (field.SemanticIndex ? 1 : 15)) return {};
					clipping |= 1u << field.SemanticIndex;
					continue;
				}
				const auto reg = field.Register;
				const auto bits = static_cast<unsigned>(field.Mask);
				if (reg >= occupied.size() || !bits || bits > 15 || (occupied[reg] & bits)) return {};
				occupied[reg] |= bits;
				const UINT start = std::countr_zero(bits);
				const UINT width = std::popcount(bits);
				if ((bits >> start) != (1u << width) - 1) return {};

				std::string semantic(field.SemanticName);
				if (semantic.empty() || !std::ranges::all_of(semantic, [](unsigned char c) {
					return std::isalnum(c) || c == '_';
				})) return {};
				for (char& ch : semantic) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
				const bool position = field.SystemValueType == D3D_NAME_POSITION;
				if (position) {
					if (located || width != 4 || field.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32) return {};
					located = true;
				} else if (field.SystemValueType != D3D_NAME_UNDEFINED) return {};
				layout.push_back({ 4 * reg + start, width, field.ComponentType, std::move(semantic), field.SemanticIndex, position });
			}
			if (!located || (view == View::Output && clipping != 3)) return {};
			std::ranges::sort(layout, {}, &Channel::firstLane);
			return layout;
		}

		// A triangle can contribute to five disjoint regions. Three invocations handle
		// at most two regions each, staying under the D3D11 scalar output budget even
		// with a nearly full set of varyings. RestartStrip isolates the regions.
		constexpr char kernel[] = R"shader(
struct Aperture {
    float4 depth;
    row_major float4x4 edges;
};
cbuffer ThresholdApertures : register(b0) {
    uint4 limits;
    Aperture windows[5];
};
struct Fragment {
    Payload attributes;
    float4 border : SV_ClipDistance0;
    float nearSide : SV_ClipDistance1;
};
[instance(3)] [maxvertexcount(6)]
void ThresholdWindow(inout TriangleStream<Fragment> outputStrip,
                     triangle Payload corners[3], uint lane : SV_GSInstanceID)
{
    for (uint window = lane; window < limits.x; window += 3) {
        [unroll] for (int corner = 0; corner != 3; ++corner) {
            Fragment result;
            result.attributes = corners[corner];
            float4 screen = result.attributes.projected;
            result.nearSide = dot(screen, windows[window].depth);
            result.border = mul(windows[window].edges, screen);
            outputStrip.Append(result);
        }
        outputStrip.RestartStrip();
    }
}
)shader";

		std::string Source(const Layout& layout, std::uint32_t centroid)
		{
			std::string src = "struct Payload {\n";
			for (const auto& c : layout) {
				if (c.position) {
					src += "float4 projected : SV_POSITION;\n";
					continue;
				}
				switch (c.scalar) {
				case D3D_REGISTER_COMPONENT_UINT32: src += "nointerpolation uint"; break;
				case D3D_REGISTER_COMPONENT_SINT32: src += "nointerpolation int"; break;
				case D3D_REGISTER_COMPONENT_FLOAT32:
					if (centroid & (1u << (c.firstLane / 4))) src += "centroid ";
					src += "float";
					break;
				default: return {};
				}
				if (c.width > 1) src += std::to_string(c.width);
				src += " lane" + std::to_string(c.firstLane) + " : " + c.semantic + std::to_string(c.ordinal) + ";\n";
			}
			return src + "};\n" + kernel;
		}

		// FXC can merge two partially occupied registers. Separate them with centroid
		// interpolation only after a failed layout check. Keep smooth floats smooth.
		std::vector<std::uint32_t> PackingChoices(const Layout& layout)
		{
			std::array<unsigned, 32> used{};
			std::uint32_t candidates = 0;
			for (const auto& c : layout) {
				const unsigned row = c.firstLane / 4;
				used[row] += c.width;
				if (!c.position && c.scalar == D3D_REGISTER_COMPONENT_FLOAT32) candidates |= 1u << row;
			}
			std::vector<std::uint32_t> choices{ 0 };
			for (unsigned row = 32; row-- > 0;) {
				if (used[row] >= 4) candidates &= ~(1u << row);
				if (candidates & (1u << row)) choices.push_back(1u << row);
			}
			if (choices.size() > 2) {
				for (auto mask : { 0xAAAAAAAAu, 0x55555555u, 0xFFFFFFFCu, 0xFFFFFFFFu }) {
					const auto option = candidates & mask;
					if (std::ranges::find(choices, option) == choices.end()) choices.push_back(option);
				}
			}
			return choices;
		}
	}

	std::optional<Layout> Describe(Reflect query, const void* data, std::size_t size)
	{
		return Inspect(query, data, size, View::Vertex);
	}

	Program Generate(const Layout& required, Reflect query, decltype(&D3DCompile) build)
	{
		Program result;
		if (!build || !query || required.empty()) return result;
		for (const auto& c : required) {
			if (c.firstLane >= 128 || !c.width || c.width > 4) return result;
		}
		for (auto policy : PackingChoices(required)) {
			const auto src = Source(required, policy);
			if (src.empty()) break;
			ComPtr<ID3DBlob> log, compiled;
			++result.trials;
			if (FAILED(build(src.c_str(), src.size(), "ThresholdWindow.hlsl", nullptr, nullptr, "ThresholdWindow",
				"gs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
				compiled.GetAddressOf(), log.GetAddressOf())) || !compiled) {
				if (log) result.failure.assign(static_cast<const char*>(log->GetBufferPointer()), log->GetBufferSize());
				continue;
			}
			const auto linked = [&](View side) {
				return Inspect(query, compiled->GetBufferPointer(), compiled->GetBufferSize(), side) == required;
			};
			if (linked(View::Input) && linked(View::Output)) {
				result.bytecode = std::move(compiled);
				result.failure.clear();
				break;
			}
			result.failure = "vertex layout changed during geometry shader compilation";
		}
		return result;
	}

	bool Upload(ID3D11DeviceContext* context, const Uniforms& constants, ComPtr<ID3D11Buffer>& buffer)
	{
		if (!context || constants.count > constants.regions.size()) return false;
		if (!buffer) {
			ComPtr<ID3D11Device> device;
			context->GetDevice(device.GetAddressOf());
			const CD3D11_BUFFER_DESC format(sizeof(Uniforms), D3D11_BIND_CONSTANT_BUFFER,
				D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
			if (!device || FAILED(device->CreateBuffer(&format, nullptr, buffer.GetAddressOf())) || !buffer) return false;
		}
		D3D11_MAPPED_SUBRESOURCE mapping{};
		if (FAILED(context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapping))) return false;
		std::memcpy(mapping.pData, &constants, sizeof(constants));
		context->Unmap(buffer.Get(), 0);
		return true;
	}
}
