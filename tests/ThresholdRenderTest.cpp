// Offline D3D11 and x64 ABI tests. No Skyrim process or game data writes.
#include "DoorClip.h"
#include "SkyPass.h"
#include "LightBudget.h"
#include "FeatureData.h"
#include <memory>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

using namespace Portal::DoorClip;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

static void Require(bool ok, const char* why)
{
	if (!ok) throw std::runtime_error(why);
}

using Word = std::uintptr_t;
static int forwarded, protectedCalls;
static void __fastcall Observe(Word owner, Word cell, Word a, Word b, Word extra)
{
	Require(owner == 11 && cell == 17 && a == 30 && b == 45 && extra == 55, "argument loss on resume");
	++forwarded;
}
extern "C" {
	void ThresholdCellEntry(Word, Word, Word, Word, Word);
	decltype(&Observe) ThresholdResumeCell = Observe;
	bool ThresholdProtectCell(Word owner, Word cell)
	{
		Require(owner == 11, "wrong cell owner");
		++protectedCalls;
		return cell == 0 || cell == 16;
	}
}
static ComPtr<ID3DBlob> Compile(const std::string& code, const char* profile)
{
	ComPtr<ID3DBlob> obj, error;
	if (FAILED(D3DCompile(code.data(), code.size(), nullptr, nullptr, nullptr, "main", profile,
		D3DCOMPILE_ENABLE_STRICTNESS, 0, &obj, &error))) {
		if (error) std::cerr << static_cast<const char*>(error->GetBufferPointer()) << '\n';
		throw std::runtime_error("fixture compilation");
	}
	return obj;
}
static void StateTest(ID3D11Device* gpu, ID3D11DeviceContext* ctx)
{
	// An SRV and RTV swap roles during the pass. Restoring the SRV before
	// releasing the temporary render target would silently replace it with null.
	const CD3D11_TEXTURE2D_DESC spec(DXGI_FORMAT_R8G8B8A8_UNORM,16,16,1,1,
		D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
	ComPtr<ID3D11RenderTargetView> rtv[2];
	ComPtr<ID3D11ShaderResourceView> srv[2];
	for (int i = 0; i < 2; ++i) {
		ComPtr<ID3D11Texture2D> tex;
		Require(SUCCEEDED(gpu->CreateTexture2D(&spec,nullptr,&tex)) &&
			SUCCEEDED(gpu->CreateRenderTargetView(tex.Get(),nullptr,&rtv[i])) &&
			SUCCEEDED(gpu->CreateShaderResourceView(tex.Get(),nullptr,&srv[i])), "dual-use resource");
	}
	ctx->OMSetRenderTargets(1,rtv[0].GetAddressOf(),nullptr);
	ctx->PSSetShaderResources(1,1,srv[1].GetAddressOf());
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
	const D3D11_VIEWPORT original{2,1,8,9,0,1};
	ctx->RSSetViewports(1,&original);
	Portal::SkyPass::Pipeline pipeline;
	Require(pipeline.Allocate(gpu,64), "sky pipeline");
	{
		Portal::SkyPass::Bindings state(ctx);
		state.Target(rtv[1].Get(),srv[0].Get(),nullptr);
		pipeline.Apply(ctx,{0,0,16,16,0,1},false);
		ComPtr<ID3D11ShaderResourceView> temp;
		ctx->PSGetShaderResources(0,1,&temp);
		Require(temp.Get()==srv[0].Get(), "sky input");
	}
	ComPtr<ID3D11RenderTargetView> out;
	ComPtr<ID3D11ShaderResourceView> in;
	ctx->OMGetRenderTargets(1,&out,nullptr);
	ctx->PSGetShaderResources(1,1,&in);
	D3D11_VIEWPORT found{};
	UINT size=1;
	ctx->RSGetViewports(&size,&found);
	D3D11_PRIMITIVE_TOPOLOGY topology{};
	ctx->IAGetPrimitiveTopology(&topology);
	Require(out.Get()==rtv[0].Get() && in.Get()==srv[1].Get() && size==1 &&
		found.Width==8 && found.Height==9 && topology==D3D11_PRIMITIVE_TOPOLOGY_LINELIST, "pipeline restoration");
	ctx->ClearState();
	std::cout << "Sky pass: RTV/SRV role reversal, viewport and topology restored PASS\n";
}
static void RasterTest(ID3D11Device* gpu, ID3D11DeviceContext* ctx)
{
	const auto vs = Compile(R"(
struct Vertex { float4 pos:SV_POSITION; float2 uv:TEXCOORD; };
Vertex main(uint id:SV_VertexID) {
    Vertex v;
    v.pos = float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0.5, 1);
    v.uv = (v.pos.xy + 1) * 0.5;
    return v;
})", "vs_5_0");
	const auto ps = Compile("float4 main(float4 p:SV_Position,float2 uv:TEXCOORD):SV_Target{return float4(uv,1,1);}", "ps_5_0");
	auto layout = Describe(D3DReflect, vs->GetBufferPointer(), vs->GetBufferSize());
	Require(layout.has_value(), "fixture vertex description");
	auto program = Generate(*layout, D3DReflect, D3DCompile);
	if (!program.bytecode) std::cerr << program.failure << '\n';
	Require(program.bytecode != nullptr, "fixture GS generation");
	ComPtr<ID3D11VertexShader> vertex;
	ComPtr<ID3D11PixelShader> pixel;
	ComPtr<ID3D11GeometryShader> cut;
	Require(SUCCEEDED(gpu->CreateVertexShader(vs->GetBufferPointer(),vs->GetBufferSize(),nullptr,&vertex)), "VS creation");
	Require(SUCCEEDED(gpu->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&pixel)), "PS creation");
	Require(SUCCEEDED(gpu->CreateGeometryShader(program.bytecode->GetBufferPointer(),
		program.bytecode->GetBufferSize(),nullptr,&cut)), "GS creation");
	ComPtr<ID3D11Texture2D> surface, read;
	ComPtr<ID3D11RenderTargetView> rtv;
	CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R8G8B8A8_UNORM,64,64,1,1,D3D11_BIND_RENDER_TARGET);
	Require(SUCCEEDED(gpu->CreateTexture2D(&d,nullptr,&surface)) &&
		SUCCEEDED(gpu->CreateRenderTargetView(surface.Get(),nullptr,&rtv)), "test render target");
	d.Usage=D3D11_USAGE_STAGING;
	d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
	d.BindFlags=0;
	Require(SUCCEEDED(gpu->CreateTexture2D(&d,nullptr,&read)), "readback");
	D3D11_VIEWPORT vp{0,0,64,64,0,1};
	ctx->RSSetViewports(1,&vp);
	ctx->OMSetRenderTargets(1,rtv.GetAddressOf(),nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vertex.Get(),nullptr,0);
	ctx->PSSetShader(pixel.Get(),nullptr,0);
	ctx->GSSetShader(cut.Get(),nullptr,0);
	ComPtr<ID3D11Buffer> cb;
	const float black[4]{};
	for (unsigned count : {0u,1u,2u,3u,4u,5u,6u}) {
		Uniforms scene{};
		scene.count=count;
		for (unsigned i=0;i<5;++i) {
			auto& r=scene.regions[i];
			// Five 8-pixel windows at x=4,16,28,40,52, vertically centered.
			r.depth={0,0,1,-0.25f};
			const float left=(4+12*i)/32.0f-1.0f;
			r.sides={{{1,0,0,-left},{-1,0,0,left+0.25f},{0,1,0,0.5f},{0,-1,0,0.5f}}};
			if (i==1) r.depth[3]=-0.75f; // one window must fail the depth test
		}
		if (count==6) {
			Require(!Upload(ctx,scene,cb), "invalid count");
			continue;
		}
		Require(Upload(ctx,scene,cb),"constant upload");
		ctx->GSSetConstantBuffers(0,1,cb.GetAddressOf());
		ctx->ClearRenderTargetView(rtv.Get(),black);
		ctx->Draw(3,0);
		ctx->CopyResource(read.Get(),surface.Get());
		D3D11_MAPPED_SUBRESOURCE map{};
		Require(SUCCEEDED(ctx->Map(read.Get(),0,D3D11_MAP_READ,0,&map)), "read pixels");
		for (int y=0;y<64;y++) for(int x=0;x<64;x++) {
			const auto* p=static_cast<const unsigned char*>(map.pData)+y*map.RowPitch+4*x;
			const auto slot=static_cast<unsigned>(x-4)/12;
			const bool inside=y>=16 && y<48 && slot<count && slot!=1 && (x-4)%12<8;
			Require((p[3]!=0)==inside,"clip coverage or strip separation");
			if (inside) Require(std::abs(p[0]-(4*x+2))<=1 && std::abs(p[1]-(254-4*y))<=1,"UV interpolation");
		}
		ctx->Unmap(read.Get(),0);
	}
	ctx->ClearState();
	std::cout << "D3D11 WARP: 24576 pixels, 0..5 regions, depth rejection, interpolation and overflow PASS\n";
}
static void SkyShaders(const fs::path& source)
{
	std::ifstream file(source, std::ios::binary);
	std::string code((std::istreambuf_iterator<char>(file)), {});
	const std::string open = "static constexpr char kSrc[] = R\"(";
	const auto begin = code.find(open);
	Require(begin != std::string::npos, "sky HLSL source");
	const auto end = code.find(")\";", begin+open.size());
	Require(end != std::string::npos, "sky HLSL terminator");
	code = code.substr(begin+open.size(),end-begin-open.size());
	for (const auto* entry : {"VS", "PS", "PSAtmo"}) {
		ComPtr<ID3DBlob> compiled, errors;
		const auto hr = D3DCompile(code.data(),code.size(),nullptr,nullptr,nullptr,entry,
			*entry=='V' ? "vs_5_0" : "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&compiled,&errors);
		if (FAILED(hr) && errors) std::cerr << static_cast<const char*>(errors->GetBufferPointer());
		Require(SUCCEEDED(hr) && compiled, "sky HLSL compilation");
	}
	std::cout << "Threshold sky: VS, PS and PSAtmo compilation PASS\n";
}
static void CachedLayouts(const fs::path& root, ID3D11Device* gpu)
{
	std::set<Layout> layouts;
	unsigned checked=0, retry=0, failed=0, rejected=0;
	for (const auto& file:fs::recursive_directory_iterator(root)) {
		const auto ext=file.path().extension();
		if (!file.is_regular_file() || (ext!=L".bin" && ext!=L".vso")) continue;
		std::ifstream in(file.path(),std::ios::binary);
		std::vector<char> bytes((std::istreambuf_iterator<char>(in)),{});
		if (bytes.size()<32 || std::memcmp(bytes.data(),"DXBC",4)!=0) continue;
		ComPtr<ID3D11ShaderReflection> reflect;
		D3D11_SHADER_DESC info{};
		if (FAILED(D3DReflect(bytes.data(),bytes.size(),IID_PPV_ARGS(&reflect))) ||
			FAILED(reflect->GetDesc(&info)) || D3D11_SHVER_GET_TYPE(info.Version)!=D3D11_SHVER_VERTEX_SHADER) continue;
		++checked;
		auto layout=Describe(D3DReflect,bytes.data(),bytes.size());
		if (!layout) { ++rejected; continue; }
		if (!layouts.insert(*layout).second) continue;
		auto p=Generate(*layout,D3DReflect,D3DCompile);
		ComPtr<ID3D11GeometryShader> gs;
		if (!p.bytecode || FAILED(gpu->CreateGeometryShader(p.bytecode->GetBufferPointer(),
			p.bytecode->GetBufferSize(),nullptr,&gs))) {
			if (failed++<6) std::cerr << file.path().filename().string() << " " << p.failure << '\n';
		} else if (p.trials>1) ++retry;
	}
	std::cout << "VS blobs=" << checked << " layouts=" << layouts.size() << " repacked=" << retry
	          << " rejected=" << rejected << " failed=" << failed << '\n';
	Require(checked && !layouts.empty() && !failed && !rejected,"cached VS compatibility");
}
static void LightTest()
{
	struct Emitter { float d; };
	struct Entry { std::shared_ptr<Emitter> light; unsigned unk046; };
	using Ref = std::shared_ptr<Entry>;
	using Queue = std::vector<Ref>;
	auto make = [](float d) { return std::make_shared<Entry>(std::make_shared<Emitter>(d), 1u); };
	auto alias = [](const Ref& r) { return std::make_shared<Entry>(r->light, 7u); };
	auto distance = [](const Ref& r) { return r->light->d; };
	using namespace Portal::LightBudget;
	Queue active{make(1)}, shadow{make(1)}, queue, remove;
	Batch<Ref> frame;
	for (int i = 40; i > 0; --i) queue.push_back(make(static_cast<float>(i)));
	const Queue input = queue;
	queue.insert(queue.end(), { {}, std::make_shared<Entry>(), alias(input.back()), alias(active[0]), alias(shadow[0]) });
	remove.push_back(alias(input[2]));
	frame.Select(queue, active, shadow, remove, distance);
	Require(active[0]->unk046 == 7 && shadow[0]->unk046 == 1, "active and shadow flags");
	Require(queue.size() == 32 && !frame.Empty(), "batch capacity");
	for (std::size_t i = 0; i < 32; ++i) Require(queue[i] == input[39-i], "nearest lights first");
	queue = { alias(input[4]) };
	active.push_back(alias(input[5]));
	shadow.push_back(input[6]);
	remove = { alias(input[1]) };
	frame.Reconcile(queue, active, shadow, remove);
	Require(frame.Empty() && queue.size() == 4 && queue[1] == input[0] &&
		queue[2] == input[3] && queue[3] == input[7], "deferred queue after concurrent changes");
	queue.push_back(alias(queue.back()));
	frame.Select(queue, active, shadow, remove, distance);
	Require(frame.Empty() && queue.size() == 4 && queue[1] == input[0], "small queue ordering");
	queue.clear();
	for (unsigned i = 0; i < 33; ++i) queue.push_back(make(2));
	queue.insert(queue.begin(), make(std::numeric_limits<float>::quiet_NaN()));
	auto tie = queue;
	frame.Select(queue, active, shadow, remove, distance);
	Require(queue.size() == 32 && std::equal(queue.begin(), queue.end(), tie.begin()+1), "tie and NaN");
	queue.clear();
	frame.Reconcile(queue, active, shadow, remove);
	Require(queue == Queue{tie.front(), tie.back()}, "deferred tie order");
	Identities<Ref> cancel;
	cancel.Remember(tie.back());
	queue.insert(queue.begin(), alias(tie.back()));
	Require(Extract(queue, [&](const Ref& ref) { return cancel.Includes(ref); }) == 2 &&
		queue == Queue{tie.front()}, "cancel by wrapper or emitter");
	std::cout << "Lights: nearest 32, flags, aliases, nulls, ties, cancellation and mid-update changes PASS\n";
}
static void FeatureTests()
{
	using namespace Portal::FeatureData;
	const auto modern = Profile::os227;
	Require(Select(k227,true)==modern && Select(k227,false)==Profile::bypass &&
		Select(0,true)!=modern && Select(k227+1,true)!=modern, "2.27 version and toggle");
	auto put=[](auto& buf,unsigned pos,auto val) { std::memcpy(buf.data()+pos,&val,4); };
	for (const auto size : { 0xDE0u, 0xF40u }) {
		std::vector<std::uint8_t> host(size);
		put(host,0x5C0,2.2f);
		put(host,0x420,1u);
		put(host,0x428,1u); // UseStaticIBL = 1 (Open Shaders default — must NOT disable in-world IBL!)
		put(host,0x140,99.25f); // live WetnessEffects Time indoors
		put(host,0x150,1u);     // EnableWetnessEffects = 1
		put(host,0x154,0.75f);  // MaxRainWetness
		put(host,0x158,0.60f);  // MaxPuddleWetness
		put(host,0xCE0,1u);     // RainRefraction Enable = 1 (must be zeroed for doorway preview)
		put(host,0x810,1u);
		put(host,0x930,1u);
		put(host,0x874,1u);
		put(host,0x960,0x12345678u); // first word after height fog
		auto ext=host;
		put(ext,0x140,12.5f);   // older outdoor Time (must be replaced by liveTime 99.25)
		put(ext,0x144,1.0f);    // Raining
		put(ext,0x148,0.82f);   // Wetness
		put(ext,0x14C,0.71f);   // PuddleWetness
		put(ext,0x470,1.25f);
		put(ext,0x5BC,2.5f);
		put(ext,0x81C,77.f);
		put(ext,0x828,100.f);
		put(ext,0x960,0x98765432u);
		if(size==0xF40) {
			put(ext,0xE10,1u);
			put(ext,0xE40,2.f);
			put(ext,0xE44,3.f);
			put(ext,0xEA0,2u);
		}
		const Inputs allowed{ 5, -5, -10, true, true, true, false, true, 1.0f };
		auto dst=host;
		auto result=Build(modern,dst,ext,allowed);
		Require(result.valid && result.outdoor && result.useIBL && result.useWetness &&
			result.disabledRainRefraction && result.useSnow==(size==0xF40),"full and compact");
		Require(Read(dst,0x428)==0u && Read(dst,0xCE0)==0u,"UseStaticIBL and RainRefraction cleared");
		Require(Read<float>(dst,0x140)==99.25f && Read<float>(dst,0x144)==1.0f &&
			Read<float>(dst,0x148)==0.82f && Read<float>(dst,0x14C)==0.71f,"wetness copied with live Time");
		Require(Read<float>(dst,0x470)==1.25f && Read<float>(dst,0x5BC)==2.5f &&
			Read<float>(dst,0x81C)==67.f && Read<float>(dst,0x828)==90.f && !Read(dst,0x874) &&
			!Read(dst,0x930) && Read(dst,0x960)==0x12345678u,"fog heights and adjacent feature");
		if (size==0xF40)
			Require(result.mapX==10.f && result.mapY==-15.f && !Read(dst,0xEA0) && Read<float>(dst,0xDF4)==-10.f,
				"snow coordinates and spheres");
		auto stale=allowed;
		stale.differentWeather=true;
		dst=host;
		result=Build(modern,dst,ext,stale);
		Require(result.outdoor && !result.useIBL && !Read(dst,ibl) && !Read(dst,0x810) &&
			Read<float>(dst,0x5BC)==2.5f && result.useWetness &&
			Read<float>(dst,0x140)==99.25f && Read<float>(dst,0x148)==0.75f &&
			Read<float>(dst,0x14C)==0.60f, "stale light excluded while rainy wetness synthesized");
		dst=host;
		result=Build(modern,dst,ext,{});
		Require(result.valid && !result.outdoor && !result.useSnow && !result.useWetness && !Read(dst,ibl) &&
			!Read(dst,0x810) && !Read(dst,0x470) && Read<float>(dst,0x148)==0.0f,"no cross-world borrowing and dry clear");
		dst=host;
		result=Build(modern,dst,{},allowed);
		Require(result.valid && !result.outdoor && !Read(dst,ibl) && result.useWetness &&
			Read<float>(dst,0x144)==1.0f && Read<float>(dst,0x148)==0.75f &&
			Read<float>(dst,0x14C)==0.60f,"cold start rainy wetness synthesis");
		auto wetOptOut=host;
		put(wetOptOut,0x150,0u);
		dst=wetOptOut;
		result=Build(modern,dst,{},allowed);
		Require(result.valid && !result.useWetness && Read<float>(dst,0x148)==0.0f,"wetness respects user toggle");
		dst=host;
		auto unavailable=allowed;
		unavailable.iblTextures=unavailable.snowTextures=false;
		result=Build(modern,dst,ext,unavailable);
		Require(!result.useIBL && !result.useSnow && !Read(dst,ibl),"missing resources");
		dst=host;
		Require(!Build(Profile::bypass,dst,ext,allowed).valid && !Build(Profile::legacy,dst,ext,allowed).valid &&
			dst==host,"no accidental legacy writes");
		put(dst,0x5C0,std::numeric_limits<float>::quiet_NaN());
		auto copy=dst;
		Require(!Build(modern,dst,ext,allowed).valid && copy==dst,"invalid gamma");
		copy.resize(size-4);
		Require(!Identify(modern,copy.size()),"truncated layout");
	}
	std::vector<std::uint8_t> prior(0xD00);
	put(prior,0x5B0,2.2f);
	Require(Validate(Profile::legacy,prior)==&old && !Validate(modern,prior),"legacy isolation");

	// Scheme 2 RDEF auto-discovery test on a synthetic CS 1.x / future-version cbuffer layout.
	const auto customPS = Compile(R"(
struct WetnessEffectsSettings {
	row_major float4x4 OcclusionViewProj;
	float Time;
	float Raining;
	float Wetness;
	float PuddleWetness;
	uint EnableWetnessEffects;
	float MaxRainWetness;
	float MaxPuddleWetness;
	float pad0;
};
struct IBLSettings {
	uint EnableIBL;
	uint PreserveFogLuminance;
	uint UseStaticIBL;
	float pad0;
	float EnvIBLScale;
	float SkyIBLScale;
	float2 pad1;
};
struct LinearLightingSettings {
	uint enableLinearLighting;
	uint enableACEScg;
	float pad0;
	float pad1;
	float diffuseGamma;
	float3 pad2;
};
struct RainRefractionSettings {
	uint Enable;
	float3 pad0;
};
cbuffer FeatureData : register(b6) {
	float4 customPrefix[8];
	WetnessEffectsSettings wetnessEffectsSettings;
	IBLSettings iblSettings;
	LinearLightingSettings linearLightingSettings;
	RainRefractionSettings rainRefractionSettings;
};
float4 main() : SV_Target {
	return float4(wetnessEffectsSettings.Wetness, iblSettings.EnvIBLScale,
		linearLightingSettings.diffuseGamma, rainRefractionSettings.Enable);
})", "ps_5_0");
	const auto rdef = Portal::FeatureData::Reflect(D3DReflect, customPS->GetBufferPointer(), customPS->GetBufferSize());
	Require(rdef.has_value() && rdef->reflected && rdef->bufferSize == 0x130u &&
		rdef->wetness.Valid() && rdef->wetness.offset == 0x80u &&
		rdef->hasIBL && rdef->iblOffset == 0xE0u &&
		rdef->hasLinear && rdef->linear == 0x100u &&
		rdef->rainRefraction.Valid() && rdef->rainRefraction.offset == 0x120u,
		"RDEF custom CS layout discovery");
	std::vector<std::uint8_t> customBuf(rdef->bufferSize);
	put(customBuf, rdef->linear + rdef->linearGamma, 2.2f);
	put(customBuf, rdef->wetness.offset + rdef->wetness.time, 42.0f);
	put(customBuf, rdef->wetness.offset + rdef->wetness.enable, 1u);
	put(customBuf, rdef->wetness.offset + rdef->wetness.maxRain, 0.9f);
	put(customBuf, rdef->wetness.offset + rdef->wetness.maxPuddle, 0.8f);
	put(customBuf, rdef->rainRefraction.offset, 1u);
	auto customExt = customBuf;
	put(customExt, rdef->iblOffset + rdef->iblEnable, 1u);
	put(customExt, rdef->iblOffset + rdef->iblUseStatic, 1u);
	put(customExt, rdef->wetness.offset + rdef->wetness.time, 5.0f);
	put(customExt, rdef->wetness.offset + rdef->wetness.raining, 1.0f);
	put(customExt, rdef->wetness.offset + rdef->wetness.wetness, 0.77f);
	put(customExt, rdef->wetness.offset + rdef->wetness.puddleWetness, 0.66f);
	auto customDst = customBuf;
	const auto customRes = BuildWithLayout(*rdef, &*rdef, true, customDst, customExt,
		{ 0, 0, 0, true, true, false, false, true, 1.0f });
	Require(customRes.valid && customRes.useIBL && customRes.useWetness && customRes.disabledRainRefraction &&
		Read(customDst, rdef->iblOffset + rdef->iblUseStatic) == 0u &&
		Read(customDst, rdef->rainRefraction.offset) == 0u &&
		Read<float>(customDst, rdef->wetness.offset + rdef->wetness.time) == 42.0f &&
		Read<float>(customDst, rdef->wetness.offset + rdef->wetness.wetness) == 0.77f,
		"RDEF custom BuildWithLayout");
	std::cout << "FeatureData PASS: RDEF auto-discovery, 2.27 full/compact, WetnessEffects, UseStaticIBL, RainRefraction, fog, snow, legacy\n";
}

static void Inspect227(const fs::path& root,const fs::path& dll)
{
	using namespace Portal::FeatureData;
	Require(Version(dll.c_str())==k227,"Open Shaders DLL version");
	unsigned withSnow=0,noSnow=0;
	for (auto dir : {"Lighting","Effect"}) {
		for (const auto& f : fs::directory_iterator(root/dir)) {
			if (f.path().extension()!=L".pso") continue;
			std::ifstream input(f.path(),std::ios::binary);
			std::vector<char> bytes((std::istreambuf_iterator<char>(input)),{});
			ComPtr<ID3D11ShaderReflection> shader;
			Require(SUCCEEDED(D3DReflect(bytes.data(),bytes.size(),IID_PPV_ARGS(&shader))),"PS reflection");
			auto* cb=shader->GetConstantBufferByName("SharedData::FeatureData");
			D3D11_SHADER_BUFFER_DESC desc{};
			Require(cb && SUCCEEDED(cb->GetDesc(&desc)),"FeatureData descriptor");
			const auto* layout=Identify(Profile::os227,desc.Size);
			Require(layout!=nullptr,"unrecognized cached layout");
			const auto reflected=Portal::FeatureData::Reflect(D3DReflect,bytes.data(),bytes.size());
			Require(reflected.has_value() && reflected->bufferSize==desc.Size &&
				reflected->wetness.Valid() && reflected->wetness.offset==wetness227 &&
				reflected->wetness.size==wetnessSize227 &&
				reflected->rainRefraction.Valid() && reflected->rainRefraction.offset==rainRefraction227 &&
				reflected->hasIBL && reflected->iblOffset==ibl && reflected->iblSize==layout->iblSize &&
				reflected->hasFog && reflected->fog==layout->fog && reflected->snow==layout->snow,
				"RDEF parity with 2.27 PSO");
			auto check=[&](const char* label,unsigned start,unsigned size) {
				auto* field=cb->GetVariableByName(label);
				D3D11_SHADER_VARIABLE_DESC d{};
				Require(field && SUCCEEDED(field->GetDesc(&d)) && d.StartOffset==start && d.Size==size,label);
				return field->GetType();
			};
			auto member=[](ID3D11ShaderReflectionType* type,const char* name,unsigned offset) {
				D3D11_SHADER_TYPE_DESC d{};
				auto* field=type->GetMemberTypeByName(name);
				Require(field && SUCCEEDED(field->GetDesc(&d)) && d.Offset==offset,name);
			};
			auto* ambient=check("SharedData::iblSettings",ibl,layout->iblSize);
			member(ambient,"DALCMode",0x24);
			check("SharedData::csUtilitySettings",layout->utility,utilitySize);
			auto* ll=check("SharedData::linearLightingSettings",layout->linear,linearSize);
			member(ll,"diffuseGamma",0x10);
			member(ll,"ambientMult",0x2C);
			auto* fog=check("SharedData::exponentialHeightFogSettings",layout->fog,layout->fogSize);
			member(fog,"fogHeight",height);
			member(fog,"fogHeight2",height2);
			member(fog,"volumetricFogEnabled",volume);
			member(fog,"mistsEnabled",layout->mists);
			if (layout->snow) {
				auto* snow=check("SharedData::snowCoverSettings",layout->snow,snowSize);
				member(snow,"SnowHeightOffset",snowHeight);
				member(snow,"EnableSnowCover",snowEnable);
				member(snow,"mapScale",mapScale);
				member(snow,"mapOffset",mapOffset);
				member(snow,"FireMeltCount",fireCount);
				member(snow,"LandscapeMaterialMode",landscape);
				++withSnow;
			} else ++noSnow;
		}
	}
	Require(withSnow && noSnow,"both 2.27 cache variants required");
	std::cout << "Open Shaders DLL 2.27.0.0 and DXBC PASS: full=" << withSnow << " compact=" << noSnow << '\n';
}

int main(int argc, char** argv)
{
	try {
		FeatureTests();
		if (argc>3) Inspect227(argv[1],argv[3]);
		LightTest();
		for (Word value : { 0, 16, 17 }) ThresholdCellEntry(11,value,30,45,55);
		Require(protectedCalls==3 && forwarded==1,"cell branch");
		std::cout << "Cell retention: null, hold, resume, four register arguments and stack argument PASS\n";
		ComPtr<ID3D11Device> gpu;
		ComPtr<ID3D11DeviceContext> ctx;
		Require(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,
			D3D11_SDK_VERSION,&gpu,nullptr,&ctx)), "D3D11 WARP");
		StateTest(gpu.Get(),ctx.Get());
		RasterTest(gpu.Get(),ctx.Get());
		if (argc>1) CachedLayouts(argv[1],gpu.Get());
		if (argc>2) SkyShaders(argv[2]);
		return 0;
	} catch (const std::exception& err) {
		std::cerr << "FAIL " << err.what() << '\n';
		return 1;
	}
}
