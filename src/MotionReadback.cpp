#include "MotionReadback.h"

#include <DirectXPackedVector.h>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace Portal::MotionProbe
{
	using Microsoft::WRL::ComPtr;

	namespace
	{
		struct Layout
		{
			DXGI_FORMAT typed, typeless;
			UINT bytes;
			bool half;
		};
		constexpr Layout kLayouts[]{
			{ DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_TYPELESS, 4, true },
			{ DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_TYPELESS, 8, false },
			{ DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_TYPELESS, 8, true },
			{ DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_TYPELESS, 16, false }
		};

		const Layout* Describe(DXGI_FORMAT src, DXGI_FORMAT view) noexcept
		{
			for (const auto& l : kLayouts) {
				if (src == l.typed || (src == l.typeless && view == l.typed)) {
					return &l;
				}
			}
			return nullptr;
		}

		UINT Origin(UINT index, UINT count, UINT extent, UINT tile) noexcept
		{
			return ((2 * index + 1) * extent) / (2 * count) - tile / 2;
		}

		bool OnDevice(ID3D11DeviceChild* child, ID3D11Device* device)
		{
			ComPtr<ID3D11Device> owner;
			child->GetDevice(owner.GetAddressOf());
			return owner.Get() == device;
		}

		void Analyze(const D3D11_MAPPED_SUBRESOURCE& mapped, const Layout& l, Region area, Stats& s) noexcept
		{
			double peakSquared = -1;
			for (UINT row = 0; row < kRows; ++row) {
				for (UINT col = 0; col < kCols; ++col) {
					const UINT x = Origin(col, kCols, area.width, kTileW);
					const UINT y = Origin(row, kRows, area.height, kTileH);
					for (UINT j = 0; j < kTileH; ++j) {
						const auto* p = static_cast<const std::byte*>(mapped.pData) +
							static_cast<std::size_t>(row * kTileH + j) * mapped.RowPitch + col * kTileW * l.bytes;
						for (UINT i = 0; i < kTileW; ++i, p += l.bytes) {
							float uv[2];
							if (l.half) {
								std::uint16_t h[2];
								std::memcpy(h, p, sizeof(h));
								uv[0] = DirectX::PackedVector::XMConvertHalfToFloat(h[0]);
								uv[1] = DirectX::PackedVector::XMConvertHalfToFloat(h[1]);
							} else {
								std::memcpy(uv, p, sizeof(uv));
							}
							s.hash = (s.hash ^ std::bit_cast<std::uint64_t>(uv)) * 1099511628211ull;
							const double u = uv[0], v = uv[1];
							if (!std::isfinite(u) || !std::isfinite(v)) {
								if (s.bad++ == 0) {
									s.badX = x + i;
									s.badY = y + j;
								}
								continue;
							}
							++s.finite;
							s.zero += u == 0 && v == 0;
							s.sumU += u;
							s.sumV += v;
							const double dx = u * area.width, dy = v * area.height;
							const double d2 = dx * dx + dy * dy;
							s.over1 += d2 > 1;
							s.over16 += d2 > 256;
							s.over64 += d2 > 4096;
							s.overScreen += std::abs(u) >= 1 || std::abs(v) >= 1;
							s.centerOver16 += col == kCols / 2 && row == kRows / 2 && d2 > 256;
							if (d2 > peakSquared) {
								peakSquared = d2;
								s.peakX = x + i;
								s.peakY = y + j;
								s.peakU = uv[0];
								s.peakV = uv[1];
							}
						}
					}
				}
			}
			s.maxPixels = s.finite ? std::sqrt(peakSquared) : -1;
		}
	}

	HRESULT Transfer::Queue(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, DXGI_FORMAT view, Region region)
	{
		if (pending) {
			return DXGI_ERROR_WAS_STILL_DRAWING;
		}
		if (!ctx || !source || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
			return E_INVALIDARG;
		}
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		const auto* l = Describe(desc.Format, view);
		if (!l || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
			return DXGI_ERROR_UNSUPPORTED;
		}
		if (region.width < kCols * kTileW || region.height < kRows * kTileH ||
		    region.width > desc.Width || region.height > desc.Height) {
			return E_INVALIDARG;
		}
		ComPtr<ID3D11Device> device;
		ctx->GetDevice(device.GetAddressOf());
		if (!device || !OnDevice(source, device.Get())) {
			return DXGI_ERROR_INVALID_CALL;
		}
		if (!staging || submitter.Get() != device.Get() || format != l->typed) {
			D3D11_TEXTURE2D_DESC dst{};
			dst.Width = kCols * kTileW;
			dst.Height = kRows * kTileH;
			dst.MipLevels = dst.ArraySize = dst.SampleDesc.Count = 1;
			dst.Format = l->typed;
			dst.Usage = D3D11_USAGE_STAGING;
			dst.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			ComPtr<ID3D11Texture2D> next;
			HRESULT hr = device->CreateTexture2D(&dst, nullptr, next.GetAddressOf());
			if (FAILED(hr)) {
				return hr;
			}
			if (!next) return E_POINTER;
			staging.Swap(next);
			submitter = device;
			format = l->typed;
		}
		area = region;
		::GetLocalTime(&issued);
		for (UINT row = 0; row < kRows; ++row) {
			for (UINT col = 0; col < kCols; ++col) {
				const UINT x = Origin(col, kCols, area.width, kTileW);
				const UINT y = Origin(row, kRows, area.height, kTileH);
				const D3D11_BOX box{ x, y, 0, x + kTileW, y + kTileH, 1 };
				ctx->CopySubresourceRegion(staging.Get(), 0, col * kTileW, row * kTileH, 0, source, 0, &box);
			}
		}
		pending = true;
		return S_OK;
	}

	HRESULT Transfer::Poll(ID3D11DeviceContext* ctx, Stats& out)
	{
		pollOp = "mapContext";
		if (!pending || !ctx || !staging || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
			return E_INVALIDARG;
		}
		ComPtr<ID3D11Device> device;
		ctx->GetDevice(device.GetAddressOf());
		pollOp = "mapDevice";
		if (!device || device.Get() != submitter.Get()) {
			return DXGI_ERROR_INVALID_CALL;
		}
		// A delayed non-blocking staging map doubles as the completion check. The r3
		// INVALID_CALL log did not distinguish query ownership, GetData and Map.
		pollOp = "mapRead";
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr != S_OK) {
			return hr == DXGI_ERROR_WAS_STILL_DRAWING ? S_FALSE : hr;
		}
		const auto* l = Describe(format, DXGI_FORMAT_UNKNOWN);
		const bool valid = l && mapped.pData && mapped.RowPitch >= kCols * kTileW * l->bytes;
		if (valid) {
			out = {};
			Analyze(mapped, *l, area, out);
		}
		ctx->Unmap(staging.Get(), 0);
		pending = false;
		pollOp = valid ? "ok" : "mapLayout";
		return valid ? S_OK : E_FAIL;
	}
}
