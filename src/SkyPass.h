#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>

namespace Portal::SkyPass
{
	using Microsoft::WRL::ComPtr;
	using Context = ID3D11DeviceContext;

	// The atmospheric draw borrows a small subset of the current pipeline.
	// Recover all render targets before reintroducing their potential readers.
	class Bindings
	{
		template <class Shader, auto Read, auto Write>
		class Stage
		{
			ComPtr<Shader> prior;
		public:
			void Save(Context* ctx) { (ctx->*Read)(prior.GetAddressOf(), nullptr, nullptr); }
			void Apply(Context* ctx) const { (ctx->*Write)(prior.Get(), nullptr, 0); }
		};
		Stage<ID3D11VertexShader, &Context::VSGetShader, &Context::VSSetShader> vertex;
		Stage<ID3D11HullShader, &Context::HSGetShader, &Context::HSSetShader> hull;
		Stage<ID3D11DomainShader, &Context::DSGetShader, &Context::DSSetShader> domain;
		Stage<ID3D11GeometryShader, &Context::GSGetShader, &Context::GSSetShader> geometry;
		Stage<ID3D11PixelShader, &Context::PSGetShader, &Context::PSSetShader> pixel;

		Context* ctx;
		ComPtr<ID3D11InputLayout> layout;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		ComPtr<ID3D11Buffer> vertexData, pixelData;
		ComPtr<ID3D11RasterizerState> raster;
		std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> rects{};
		UINT count = static_cast<UINT>(rects.size());
		ComPtr<ID3D11BlendState> blend;
		FLOAT tint[4]{};
		UINT mask{};
		ComPtr<ID3D11DepthStencilState> depth;
		UINT stencil{};
		ComPtr<ID3D11DepthStencilView> z;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> outputs{};
		ID3D11ShaderResourceView* textures[2]{};

	public:
		Bindings(const Bindings&) = delete;
		Bindings& operator=(const Bindings&) = delete;

		explicit Bindings(Context* context) noexcept : ctx(context)
		{
			ctx->IAGetPrimitiveTopology(&topology);
			ctx->IAGetInputLayout(layout.GetAddressOf());
			vertex.Save(ctx);
			hull.Save(ctx);
			domain.Save(ctx);
			geometry.Save(ctx);
			pixel.Save(ctx);
			ctx->VSGetConstantBuffers(0, 1, vertexData.GetAddressOf());
			ctx->PSGetConstantBuffers(0, 1, pixelData.GetAddressOf());
			ctx->PSGetShaderResources(0, 2, textures);
			ctx->RSGetViewports(&count, rects.data());
			ctx->RSGetState(raster.GetAddressOf());
			ctx->OMGetBlendState(blend.GetAddressOf(), tint, &mask);
			ctx->OMGetDepthStencilState(depth.GetAddressOf(), &stencil);
			ctx->OMGetRenderTargets(static_cast<UINT>(outputs.size()), outputs.data(), z.GetAddressOf());
		}

		void Target(ID3D11RenderTargetView* dst, ID3D11ShaderResourceView* sceneDepth, ID3D11ShaderResourceView* color) const
		{
			ID3D11ShaderResourceView* empty[2]{};
			ctx->PSSetShaderResources(0, 2, empty);
			ctx->OMSetRenderTargets(1, &dst, nullptr);
			ID3D11ShaderResourceView* input[]{ sceneDepth, color };
			ctx->PSSetShaderResources(0, 2, input);
		}

		~Bindings()
		{
			ID3D11ShaderResourceView* empty[2]{};
			ctx->PSSetShaderResources(0, 2, empty);
			ctx->OMSetRenderTargets(static_cast<UINT>(outputs.size()), outputs.data(), z.Get());
			ctx->PSSetShaderResources(0, 2, textures);
			for (auto* view : textures) if (view) view->Release();
			for (auto* target : outputs) if (target) target->Release();
			ctx->OMSetBlendState(blend.Get(), tint, mask);
			ctx->OMSetDepthStencilState(depth.Get(), stencil);
			ctx->RSSetViewports(count, rects.data());
			ctx->RSSetState(raster.Get());
			ctx->IASetPrimitiveTopology(topology);
			ctx->IASetInputLayout(layout.Get());
			vertex.Apply(ctx);
			hull.Apply(ctx);
			domain.Apply(ctx);
			geometry.Apply(ctx);
			pixel.Apply(ctx);
			ctx->VSSetConstantBuffers(0, 1, vertexData.GetAddressOf());
			ctx->PSSetConstantBuffers(0, 1, pixelData.GetAddressOf());
		}
	};

	struct Pipeline
	{
		bool attempted{};
		bool ready{};
		ComPtr<ID3D11VertexShader> vertex;
		ComPtr<ID3D11PixelShader> background, atmosphere;
		ComPtr<ID3D11Buffer> cb;
		ComPtr<ID3D11DepthStencilState> noDepth;
		ComPtr<ID3D11BlendState> overwrite;
		ComPtr<ID3D11RasterizerState> twoSided;

		bool Allocate(ID3D11Device* device, UINT bytes)
		{
			const CD3D11_BUFFER_DESC constants(bytes, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
			if (FAILED(device->CreateBuffer(&constants, nullptr, cb.GetAddressOf()))) return false;
			CD3D11_BLEND_DESC solid(D3D11_DEFAULT);
			if (FAILED(device->CreateBlendState(&solid, overwrite.GetAddressOf()))) return false;
			CD3D11_RASTERIZER_DESC faces(D3D11_DEFAULT);
			faces.CullMode = D3D11_CULL_NONE;
			if (FAILED(device->CreateRasterizerState(&faces, twoSided.GetAddressOf()))) return false;
			CD3D11_DEPTH_STENCIL_DESC ignore(D3D11_DEFAULT);
			ignore.DepthEnable = FALSE;
			ignore.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			return SUCCEEDED(device->CreateDepthStencilState(&ignore, noDepth.GetAddressOf()));
		}

		void Apply(Context* context, const D3D11_VIEWPORT& viewport, bool fog) const
		{
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->IASetInputLayout(nullptr);
			context->VSSetShader(vertex.Get(), nullptr, 0);
			context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
			context->HSSetShader(nullptr, nullptr, 0);
			context->DSSetShader(nullptr, nullptr, 0);
			context->GSSetShader(nullptr, nullptr, 0);
			context->RSSetState(twoSided.Get());
			context->RSSetViewports(1, &viewport);
			context->PSSetShader((fog ? atmosphere : background).Get(), nullptr, 0);
			context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
			context->OMSetBlendState(overwrite.Get(), nullptr, ~0u);
			context->OMSetDepthStencilState(noDepth.Get(), 0);
		}
	};
}
