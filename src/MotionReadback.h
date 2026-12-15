#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>

// No Skyrim dependencies. The offline D3D11 test uses the exact same copy and decode path.
namespace Portal::MotionProbe
{
	inline constexpr UINT kCols = 5, kRows = 3, kTileW = 32, kTileH = 16;
	inline constexpr UINT kSamples = kCols * kRows * kTileW * kTileH;

	struct Region
	{
		UINT width{}, height{};
	};

	struct Stats
	{
		UINT finite{}, zero{}, bad{}, over1{}, over16{}, over64{}, overScreen{}, centerOver16{};
		UINT peakX{}, peakY{}, badX{}, badY{};
		float peakU{}, peakV{};
		double sumU{}, sumV{}, maxPixels{};
		std::uint64_t hash{ 14695981039346656037ull };
	};

	// Borrowed for this callback only. The game and the offline harness supply this adapter.
	struct Source
	{
		ID3D11DeviceContext* context{};
		ID3D11Texture2D* texture{};
		ID3D11ShaderResourceView* srv{};
		ID3D11RenderTargetView* rtv{};
	};
	Source RendererSource();

	struct Transfer
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
		// Keep the creating device, not the scene texture or context. Query wrappers need
		// not expose the same device pointer as the texture/context pair.
		Microsoft::WRL::ComPtr<ID3D11Device> submitter;
		const char* pollOp{ "poll" };
		DXGI_FORMAT format{ DXGI_FORMAT_UNKNOWN };
		Region area{};
		SYSTEMTIME issued{};  // Local CPU clock just before the first copy, not GPU completion.
		bool pending{};

		// The caller owns one immediate context. Keep no reference to the scene texture.
		HRESULT Queue(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, DXGI_FORMAT view, Region region);
		// S_FALSE means the caller should retry on a later view without waiting or flushing.
		HRESULT Poll(ID3D11DeviceContext* ctx, Stats& out);
	};
}
