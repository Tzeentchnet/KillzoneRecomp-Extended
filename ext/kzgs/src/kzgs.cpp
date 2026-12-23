// kzgs - public API and the GS thread.
// SPDX-License-Identifier: GPL-3.0+

#include "kzgs.h"
#include "kzgs_fsr1_runtime.h"
#include "kzgs_internal.h"
#include "kzgs_pacing.h"
#include "kzgs_provider_runtime.h"
#include "kzgs_temporal_runtime.h"

#include "GS/GS.h"
#include "GS/GSRegs.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "Config.h"

#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/RedtapeWindows.h"
#include "common/StringUtil.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <emmintrin.h>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

template <typename Device>
constexpr bool HasPreSharpPresentationSource()
{
	return requires(const Device& device) { device.GetCurrentBeforeSharp(); };
}

bool kzgsHasPreSharpPresentationHook()
{
	return HasPreSharpPresentationSource<GSDevice>();
}

namespace
{
	// ---------------------------------------------------------------------------------------------------------------
	// Ring buffer: single consumer (GS thread), producers serialized by s_produce_lock.
	// Positions are monotonically increasing byte counters; the slot is pos % RING_SIZE.
	// ---------------------------------------------------------------------------------------------------------------
	enum class Cmd : u32
	{
		Wrap,
		Transfer,
		Vsync,
		WriteCSR,
		SoftReset,
		Reset,
		Resize,
		UpdateConfig,
		Sync,
		Readback,
		Call,
		Quit,
	};

	struct alignas(16) CmdHeader
	{
		Cmd cmd;
		u32 size; // payload bytes following the header, multiple of 16
		u32 a;
		u32 b;
	};
	static_assert(sizeof(CmdHeader) == 16);

	struct VsyncPayload
	{
		u8 regset1[0xF0];
		u32 csr;
		u32 imr;
		u64 siglblid;
		KzgsTemporalGuestObservation temporal;
	};
	static_assert(sizeof(VsyncPayload) % 16 == 0);

	struct SyncPoint
	{
		std::atomic<u32> done{0};
		void Signal()
		{
			done.store(1, std::memory_order_release);
			done.notify_all();
		}
		void Wait()
		{
			while (done.load(std::memory_order_acquire) == 0)
				done.wait(0, std::memory_order_acquire);
		}
	};

	struct ReadbackRequest
	{
		SyncPoint sync;
		std::vector<uint8_t>* rgba;
		int* width;
		int* height;
		int present_w = 0, present_h = 0; // >0: the image as presented in a window of this size (aspect-corrected, scaled)
		bool ok = false;
	};

	struct CallRequest
	{
		SyncPoint sync;
		std::function<void()> fn;
	};

	static constexpr size_t RING_SIZE = 32u * 1024u * 1024u;
	static constexpr u32 TRANSFER_END_OF_PACKET = 0x100;
	static constexpr u32 MAX_TRANSFER_CHUNK = 1024u * 1024u; // bytes per Transfer command

	alignas(64) static u8* s_ring = nullptr;
	alignas(64) static std::atomic<u64> s_write_pos{0};
	alignas(64) static std::atomic<u64> s_read_pos{0};
	alignas(64) static std::atomic<s32> s_queued_frames{0};
	// Wake-up hand-shake (patch 0022): atomic notify is a WakeByAddress call even when nobody sleeps, and the producer
	// (VIF1 worker) did it once per GIF packet, the consumer once per command. The sleeper announces itself first, the
	// waker checks the flag after its (seq_cst) store, so a wake-up is never lost (a sleeper that sees the new value
	// does not wait, and wait() returns at once when the value already changed). KZGS_NOTIFY_ALWAYS=1 = the old behaviour.
	alignas(64) static std::atomic<u32> s_consumer_sleeping{0};
	alignas(64) static std::atomic<u32> s_producer_waiting{0};
	static const bool s_notify_always = []() {
		const char* v = std::getenv("KZGS_NOTIFY_ALWAYS");
		return v && *v && *v != '0';
	}();
	static std::mutex s_produce_lock;
	static u64 s_local_write = 0; // producer-side copy, guarded by s_produce_lock

	static std::thread s_gs_thread;
	static std::atomic<bool> s_open{false};
	static std::atomic<bool> s_thread_failed{false};
	static uint8_t* s_caller_regs = nullptr;
	alignas(16) static u8 s_gs_regs[0x2000]; // the GS thread's copy of the privileged registers
	static std::atomic<u32> s_resolution_sequence{0};
	static std::atomic<int> s_render_width{0};
	static std::atomic<int> s_render_height{0};
	static std::atomic<int> s_output_width{0};
	static std::atomic<int> s_output_height{0};
	static int s_max_queued_frames = 2;
	static bool s_self_contained_packets = true;
	static KzgsLogFn s_log_fn = nullptr;
	static std::mutex s_upscaler_mutex;
	static KzgsUpscalerStatus s_upscaler_status;
	static KzgsTraceFn s_trace_fn = nullptr;
	static std::atomic<bool> s_gpu_timing_enabled{false};
	static std::atomic<bool> s_gpu_stage_timing_enabled{false};
	static s64 s_trace_idle_ns = 0; // GS thread only
	static s64 s_trace_upload_draw_ns = 0; // GS thread only
	static bool s_gpu_upload_draw_active = false; // GS thread only
	static inline void Trace(int id, u32 a = 0)
	{
		if (KzgsTraceFn fn = s_trace_fn)
			fn(id, a);
	}
	static u32 TraceMicroseconds(s64 nanoseconds)
	{
		return static_cast<u32>(std::clamp<s64>(
			nanoseconds / 1000, 0, static_cast<s64>(std::numeric_limits<u32>::max())));
	}
	static void TraceRenderTiming(void*, GSRenderTimingStage stage, bool begin)
	{
		Trace(12 + static_cast<int>(stage) * 2 + (begin ? 0 : 1));
	}
	static void TraceRenderGpuTiming(void*, GSGPUTimingStage stage, float milliseconds)
	{
		if (!std::isfinite(milliseconds) || milliseconds <= 0.0f)
			return;
		int id = 0;
		switch (stage)
		{
			case GSGPUTimingStage::UploadDraw: id = 20; break;
			case GSGPUTimingStage::Merge: id = 21; break;
			case GSGPUTimingStage::PresentationUpscale: id = 22; break;
			case GSGPUTimingStage::Sharpen: id = 23; break;
			case GSGPUTimingStage::FinalPresentation: id = 24; break;
			case GSGPUTimingStage::Count: return;
		}
		const double microseconds = static_cast<double>(milliseconds) * 1000.0;
		Trace(id, static_cast<u32>(std::clamp(
			microseconds, 1.0, static_cast<double>(std::numeric_limits<u32>::max()))));
	}
	static void InstallRenderTimingHooks()
	{
		const bool gpu_stages = s_gpu_timing_enabled.load(std::memory_order_relaxed) &&
			s_gpu_stage_timing_enabled.load(std::memory_order_relaxed);
		GSSetRenderTimingHooks({nullptr, &TraceRenderTiming, gpu_stages ? &TraceRenderGpuTiming : nullptr});
	}

	static bool ValidateUpscalerConfig(const KzgsConfigV1& cfg, std::string& error)
	{
		if (!kzgsIsValidUpscaler(cfg.upscaler))
		{
			error = "upscaler must be off, fsr1, fsr3, dlss or xess";
			return false;
		}
		if (cfg.upscalerSharpening < 0 || cfg.upscalerSharpening > 100)
		{
			error = "upscaler sharpening must be an integer from 0 to 100";
			return false;
		}
		if (cfg.fsr3InputMode != KzgsFsr3InputMode::Strict &&
			cfg.fsr3InputMode != KzgsFsr3InputMode::Experimental)
		{
			error = "FSR 3 input mode must be strict or experimental";
			return false;
		}
		return true;
	}

	static void ResetUpscalerStatus()
	{
		std::lock_guard lock(s_upscaler_mutex);
		s_upscaler_status = {};
	}

	static void PublishUpscalerStatus(const KzgsConfigV1& cfg)
	{
		KzgsUpscalerStatus status;
		status.requested = cfg.upscaler;
		status.requestedSharpening = cfg.upscalerSharpening;
		const bool requestedFsr1Vulkan = cfg.upscaler == KzgsUpscaler::FSR1 &&
			cfg.renderer == KzgsRenderer::Vulkan;
		const bool fsr1 = requestedFsr1Vulkan && g_gs_device &&
			g_gs_device->GetRenderAPI() == RenderAPI::Vulkan && GSIsHardwareRenderer();
		const bool vulkan = cfg.renderer == KzgsRenderer::Vulkan && g_gs_device &&
			g_gs_device->GetRenderAPI() == RenderAPI::Vulkan && GSIsHardwareRenderer();
		status.reason = cfg.upscaler == KzgsUpscaler::Off ? KzgsUpscalerReason::Disabled :
			fsr1 ? (g_gs_device->HasSurface() ? KzgsUpscalerReason::WaitingForFrame :
				KzgsUpscalerReason::NoSurface) : requestedFsr1Vulkan ? KzgsUpscalerReason::InitializationFailed :
				KzgsUpscalerReason::NotImplemented;
		kzgs::ProviderStop();
		kzgs::Fsr1Configure(fsr1, cfg.upscalerSharpening);
		if (kzgsIsTemporalUpscaler(cfg.upscaler))
		{
			const kzgs::ProviderStatus provider = kzgs::ProviderConfigure(
				cfg.upscaler, vulkan, cfg.upscalerSharpening, cfg.fsr3InputMode);
			status.reason = provider.reason;
			status.providerResult = provider.result;
			status.providerReason = provider.providerReason;
			status.providerNativeCode = provider.nativeCode;
			std::memcpy(status.providerMessage, provider.message, sizeof(status.providerMessage));
		}
		bool changed;
		{
			std::lock_guard lock(s_upscaler_mutex);
			changed = status.requested != s_upscaler_status.requested ||
				status.requestedSharpening != s_upscaler_status.requestedSharpening;
			s_upscaler_status = status;
		}
		if (changed && status.reason == KzgsUpscalerReason::NotImplemented)
		{
			const std::string message = std::string("experimental presentation upscaler ") +
				kzgsUpscalerName(status.requested) +
				" is not implemented; using existing presentation (provider sharpening inactive)";
			if (s_log_fn)
				s_log_fn(1, message.c_str());
			else
				std::fprintf(stderr, "[kzgs] %s\n", message.c_str());
		}
		else if (changed && status.requested != KzgsUpscaler::Off && status.reason != KzgsUpscalerReason::WaitingForFrame &&
			status.reason != KzgsUpscalerReason::NoSurface && !fsr1)
		{
			const std::string message = std::string("Vulkan provider fallback: ") +
				kzgsUpscalerReasonName(status.reason) +
				(status.providerMessage[0] ? std::string(" (") + status.providerMessage + ")" : "");
			if (s_log_fn)
				s_log_fn(1, message.c_str());
			else
				std::fprintf(stderr, "[kzgs] %s\n", message.c_str());
		}
	}

	static void ReportFsr1(KzgsUpscalerReason reason, bool applied)
	{
		bool changed = false;
		{
			std::lock_guard lock(s_upscaler_mutex);
			if (s_upscaler_status.requested != KzgsUpscaler::FSR1)
				return;
			const KzgsUpscaler effective = applied ? KzgsUpscaler::FSR1 : KzgsUpscaler::Off;
			const int sharpening = applied ? s_upscaler_status.requestedSharpening : 0;
			changed = s_upscaler_status.reason != reason || s_upscaler_status.effective != effective ||
				s_upscaler_status.effectiveSharpening != sharpening;
			s_upscaler_status.reason = reason;
			s_upscaler_status.effective = effective;
			s_upscaler_status.effectiveSharpening = sharpening;
		}
		if (changed)
		{
			const std::string message = std::string("Vulkan FSR1: ") + kzgsUpscalerReasonName(reason);
			if (s_log_fn)
				s_log_fn(applied ? 2 : 1, message.c_str());
			else
				std::fprintf(stderr, "[kzgs] %s\n", message.c_str());
		}
	}

	static void ReportProvider(const kzgs::ProviderStatus& provider, bool applied)
	{
		bool changed = false;
		KzgsUpscaler requested = KzgsUpscaler::Off;
		{
			std::lock_guard lock(s_upscaler_mutex);
			requested = s_upscaler_status.requested;
			if (!kzgsIsTemporalUpscaler(requested))
				return;
			const KzgsUpscaler effective = applied ? requested : KzgsUpscaler::Off;
			const int sharpening = applied ? s_upscaler_status.requestedSharpening : 0;
			changed = s_upscaler_status.reason != provider.reason || s_upscaler_status.effective != effective ||
				s_upscaler_status.effectiveSharpening != sharpening ||
				s_upscaler_status.providerResult != provider.result ||
				s_upscaler_status.providerReason != provider.providerReason ||
				s_upscaler_status.providerNativeCode != provider.nativeCode ||
				std::strncmp(s_upscaler_status.providerMessage, provider.message, sizeof(provider.message)) != 0;
			s_upscaler_status.reason = provider.reason;
			s_upscaler_status.effective = effective;
			s_upscaler_status.effectiveSharpening = sharpening;
			s_upscaler_status.providerResult = provider.result;
			s_upscaler_status.providerReason = provider.providerReason;
			s_upscaler_status.providerNativeCode = provider.nativeCode;
			std::memcpy(s_upscaler_status.providerMessage, provider.message, sizeof(provider.message));
		}
		if (changed)
		{
			const std::string message = std::string("Vulkan ") + kzgsUpscalerName(requested) + " provider: " +
				kzgsUpscalerReasonName(provider.reason) +
				(provider.message[0] ? std::string(" (") + provider.message + ")" : "") +
				(provider.nativeCode ? std::string(" [native=") + std::to_string(provider.nativeCode) + "]" : "");
			if (s_log_fn)
				s_log_fn(applied ? 2 : 1, message.c_str());
			else
				std::fprintf(stderr, "[kzgs] %s\n", message.c_str());
		}
	}

	static constexpr u32 Align16(u32 v) { return (v + 15u) & ~15u; }

	static void ResetResolutionInfo()
	{
		s_resolution_sequence.fetch_add(1, std::memory_order_acq_rel);
		s_render_width.store(0, std::memory_order_relaxed);
		s_render_height.store(0, std::memory_order_relaxed);
		s_output_width.store(0, std::memory_order_relaxed);
		s_output_height.store(0, std::memory_order_relaxed);
		s_resolution_sequence.fetch_add(1, std::memory_order_release);
	}

	static void PublishResolutionInfo()
	{
		if (!g_gs_renderer || !g_gs_device)
			return;
		const GSVector2i render = g_gs_renderer->GetInternalResolution();
		s_resolution_sequence.fetch_add(1, std::memory_order_acq_rel);
		s_render_width.store(render.x, std::memory_order_relaxed);
		s_render_height.store(render.y, std::memory_order_relaxed);
		s_output_width.store(g_gs_device->GetWindowWidth(), std::memory_order_relaxed);
		s_output_height.store(g_gs_device->GetWindowHeight(), std::memory_order_relaxed);
		s_resolution_sequence.fetch_add(1, std::memory_order_release);
	}

	// Reserves header+payload space, waiting for the consumer if needed. Returns a pointer to the header slot.
	// Must hold s_produce_lock.
	static u8* Reserve(u32 payload_bytes)
	{
		const u64 need = sizeof(CmdHeader) + Align16(payload_bytes);
		for (;;)
		{
			const u64 pos = s_local_write % RING_SIZE;
			const u64 to_end = RING_SIZE - pos;
			const u64 required = (need <= to_end) ? need : (to_end + need);
			u64 r = s_read_pos.load(std::memory_order_acquire);
			bool ring_waited = false;
			while ((RING_SIZE - (s_local_write - r)) < required)
			{
				if (!ring_waited)
				{
					ring_waited = true;
					Trace(7);
				}
				s_producer_waiting.store(1, std::memory_order_seq_cst);
				r = s_read_pos.load(std::memory_order_seq_cst);
				if ((RING_SIZE - (s_local_write - r)) >= required)
					break;
				s_read_pos.wait(r, std::memory_order_acquire);
				r = s_read_pos.load(std::memory_order_acquire);
			}
			s_producer_waiting.store(0, std::memory_order_relaxed);
			if (ring_waited)
				Trace(8);

			if (need > to_end)
			{
				// Not enough contiguous space: emit a wrap marker and restart at 0.
				CmdHeader* wrap = reinterpret_cast<CmdHeader*>(s_ring + pos);
				wrap->cmd = Cmd::Wrap;
				wrap->size = static_cast<u32>(to_end - sizeof(CmdHeader));
				wrap->a = wrap->b = 0;
				s_local_write += to_end;
				continue;
			}
			return s_ring + pos;
		}
	}

	static void Publish(u8* slot, Cmd cmd, u32 payload_bytes, u32 a, u32 b)
	{
		CmdHeader* hdr = reinterpret_cast<CmdHeader*>(slot);
		hdr->cmd = cmd;
		hdr->size = Align16(payload_bytes);
		hdr->a = a;
		hdr->b = b;
		s_local_write += sizeof(CmdHeader) + hdr->size;
		s_write_pos.store(s_local_write, std::memory_order_seq_cst);
		if (s_notify_always || s_consumer_sleeping.load(std::memory_order_seq_cst))
			s_write_pos.notify_one();
	}

	static void Push(Cmd cmd, u32 a = 0, u32 b = 0, const void* payload = nullptr, u32 payload_bytes = 0)
	{
		std::lock_guard lock(s_produce_lock);
		u8* slot = Reserve(payload_bytes);
		if (payload_bytes)
			std::memcpy(slot + sizeof(CmdHeader), payload, payload_bytes);
		Publish(slot, cmd, payload_bytes, a, b);
	}

	template <typename T>
	static void PushPtr(Cmd cmd, T* ptr)
	{
		const u64 p = reinterpret_cast<u64>(ptr);
		Push(cmd, 0, 0, &p, sizeof(p));
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Config translation
	// ---------------------------------------------------------------------------------------------------------------
	static std::string ExeDir()
	{
		return kz::host::pathToUtf8(kz::host::executableDirectory());
	}

	static GSRendererType ToRendererType(KzgsRenderer r)
	{
		switch (r)
		{
			case KzgsRenderer::D3D12: return GSRendererType::DX12;
			case KzgsRenderer::Vulkan: return GSRendererType::VK;
			case KzgsRenderer::Software: return GSRendererType::SW;
			case KzgsRenderer::D3D11:
			default: return GSRendererType::DX11;
		}
	}

	static AspectRatioType ToAspect(KzgsAspect a)
	{
		switch (a)
		{
			case KzgsAspect::Ratio16_9: return AspectRatioType::R16_9;
			case KzgsAspect::Stretch: return AspectRatioType::Stretch;
			case KzgsAspect::Ratio4_3:
			default: return AspectRatioType::R4_3;
		}
	}

	static Pcsx2Config::GSOptions MakeOptions(const KzgsConfig& cfg)
	{
		Pcsx2Config::GSOptions o;
		o.Renderer = ToRendererType(cfg.renderer);
		o.UpscaleMultiplier = static_cast<float>(std::clamp(cfg.upscale, 1, 8));
		o.TextureFiltering = static_cast<BiFiltering>(std::clamp(static_cast<int>(cfg.textureFiltering), 0, 3));
		o.MaxAnisotropy = static_cast<u8>(std::clamp(cfg.anisotropy, 0, 16));
		const bool mipmaps = cfg.mipmapMode == KzgsMipmapMode::PS2;
		o.Mipmap = mipmaps;
		o.HWMipmap = mipmaps;
		o.TriFilter = mipmaps ? TriFiltering::Automatic : TriFiltering::Off;
		o.FXAA = cfg.fxaa || (cfg.smaa && cfg.renderer == KzgsRenderer::D3D11); // SMAA rides on the FXAA slot of the post chain (kz_smaa11.cpp)
		o.LoadTextureReplacements = cfg.loadTextureReplacements;
		o.DumpReplaceableTextures = cfg.dumpTextures;
		o.DumpDirectTextures = cfg.dumpTextures;
		o.DumpPaletteTextures = cfg.dumpTextures;
		o.DumpTexturesWithFMVActive = cfg.dumpTextures;
		o.HWAA1 = cfg.edgeAA;
		o.AspectRatio = ToAspect(cfg.aspect);
		o.VsyncEnable = cfg.vsync;
		o.LinearPresent = !cfg.bilinearPresent ? GSPostBilinearMode::Off
		                : cfg.sharpPresent ? GSPostBilinearMode::BilinearSharp : GSPostBilinearMode::BilinearSmooth;
		o.CASMode = cfg.casSharpness > 0 ? GSCASMode::SharpenOnly : GSCASMode::Disabled;
		o.CAS_Sharpness = static_cast<u8>(std::clamp(cfg.casSharpness, 0, 100));
		o.UserHacks_HalfPixelOffset = static_cast<GSHalfPixelOffset>(
			std::clamp(cfg.halfPixelOffset, 0, static_cast<int>(GSHalfPixelOffset::MaxCount) - 1));
		o.UserHacks_NativeScaling = static_cast<GSNativeScaling>(
			std::clamp(cfg.nativeScaling, 0, static_cast<int>(GSNativeScaling::MaxCount) - 1));
		o.UserHacks_FillDepthHoles = true; // above 1x: closes the hairline gaps in the level that show the sky (docs/findings.md)
		o.DisableVertexShaderExpand = !cfg.vertexShaderExpand;
		o.PCRTCAntiBlur = cfg.pcrtcAntiBlur;
		o.InterlaceMode = static_cast<GSInterlaceMode>(std::clamp(cfg.interlaceMode, 0, static_cast<int>(GSInterlaceMode::Count) - 1));
		for (int i = 0; i < 4; i++)
			o.Crop[i] = std::max(cfg.crop[i], 0);
		o.Adapter = cfg.useWarp ? std::string("Microsoft Basic Render Driver") : cfg.adapter;
		o.DisableShaderCache = cfg.disableShaderCache;
		o.UseDebugDevice = cfg.debugDevice;
		o.OsdShowGPU = s_gpu_timing_enabled.load(std::memory_order_relaxed);

		// Debug aid: KZGS_GS_OPTS="Name=0|1,..." flips PCSX2 GSOptions flags without a rebuild (used to bisect renderer bugs).
		if (const char* dbg = std::getenv("KZGS_GS_OPTS"))
		{
			const std::string list(dbg);
			size_t pos = 0;
			while (pos < list.size())
			{
				size_t comma = list.find(',', pos);
				if (comma == std::string::npos)
					comma = list.size();
				const std::string item = list.substr(pos, comma - pos);
				pos = comma + 1;
				const size_t eq = item.find('=');
				if (eq == std::string::npos)
					continue;
				const std::string name = item.substr(0, eq);
				const bool v = std::atoi(item.c_str() + eq + 1) != 0;
#define KZGS_OPT(n) if (name == #n) o.n = v;
				KZGS_OPT(DisableVertexShaderExpand) KZGS_OPT(DisableFramebufferFetch) KZGS_OPT(UserHacks_DisablePartialInvalidation)
				KZGS_OPT(UserHacks_DisableSafeFeatures) KZGS_OPT(UserHacks_DisableRenderFixes) KZGS_OPT(UserHacks_DisableDepthSupport)
				KZGS_OPT(UserHacks_NativePaletteDraw) KZGS_OPT(UserHacks_EstimateTextureRegion) KZGS_OPT(UserHacks_AlignSpriteX)
				KZGS_OPT(UserHacks_MergePPSprite) KZGS_OPT(UserHacks_DrawBuffering) KZGS_OPT(UserHacks_CPUFBConversion) KZGS_OPT(PCRTCAntiBlur)
				KZGS_OPT(DisableInterlaceOffset) KZGS_OPT(SkipDuplicateFrames) KZGS_OPT(UserHacks_ReadTCOnClose)
				KZGS_OPT(UserHacks_FillDepthHoles)
#undef KZGS_OPT
			}
		}

		// No OSD: kzgs does not render PCSX2's overlays.
		o.OsdMessagesPos = OsdOverlayPos::None;
		o.OsdPerformancePos = OsdOverlayPos::None;
		return o;
	}

	static void ApplyGlobals(const KzgsConfig& cfg, const Pcsx2Config::GSOptions& opts)
	{
		EmuConfig.GS = opts;
		EmuConfig.CurrentAspectRatio = opts.AspectRatio;
		s_max_queued_frames = std::max(1, cfg.maxQueuedFrames);
		s_self_contained_packets = cfg.selfContainedGifPackets;
		kzgs::SmaaSetEnabled(cfg.smaa);
	}

	static void SetupFolders(const KzgsConfig& cfg)
	{
		const std::string exe_dir = ExeDir();
		EmuFolders::AppRoot = exe_dir;
		EmuFolders::DataRoot = exe_dir;
		EmuFolders::Resources = cfg.resourcesDir.empty() ? Path::Combine(exe_dir, "resources") : cfg.resourcesDir;
		EmuFolders::UserResources = EmuFolders::Resources;
		EmuFolders::Cache = cfg.cacheDir.empty() ? Path::Combine(exe_dir, "cache") : cfg.cacheDir;
		EmuFolders::Logs = EmuFolders::Cache;
		EmuFolders::Snapshots = Path::Combine(exe_dir, "snaps");
		EmuFolders::Videos = Path::Combine(exe_dir, "videos");
		EmuFolders::Textures = Path::Combine(exe_dir, "textures");
		// PCSX2 creates <Textures>/<serial>/dumps non-recursively, so the folder itself must exist.
		FileSystem::EnsureDirectoryExists(EmuFolders::Textures.c_str(), false);
		if (!cfg.disableShaderCache)
			FileSystem::CreateDirectoryPath(EmuFolders::Cache.c_str(), false);
	}

	static void LogCallback(LOGLEVEL level, ConsoleColors color, std::string_view message)
	{
		const int lvl = (level <= LOGLEVEL_ERROR) ? 0 : (level == LOGLEVEL_WARNING) ? 1 : 2;
		std::string msg(message);
		if (s_log_fn)
		{
			s_log_fn(lvl, msg.c_str());
		}
		else
		{
			msg += '\n';
			OutputDebugStringA(msg.c_str());
		}
	}

	// ---------------------------------------------------------------------------------------------------------------
	// GS thread
	// ---------------------------------------------------------------------------------------------------------------
	// Ultrawide: frames the caller flags as wide (the 3D world was drawn with a widened camera) are presented stretched to the
	// custom aspect ratio s_wide_ratio (PCSX2's RAuto4_3_3_2 with CurrentCustomAspectRatio); all other frames (menus, movies) use the
	// configured aspect, so they are pillarboxed in a wider window.
	static std::atomic<float> s_wide_ratio{0.0f};
	static void ApplyFrameAspect(bool wide)
	{
		const float ratio = s_wide_ratio.load(std::memory_order_relaxed);
		static int s_dbg_n = 0, s_dbg_w = 0;
		static const bool s_dbg_on = std::getenv("KZGS_ASPECT_LOG") != nullptr;
		if (s_dbg_on && (++s_dbg_n, s_dbg_w += wide ? 1 : 0, s_dbg_n % 120 == 0))
			std::fprintf(stderr, "[kzgs] aspect: %d of last 120 vsyncs wide, ratio %.4f\n", s_dbg_w, ratio), s_dbg_w = 0;
		if (ratio <= 0.0f)
			return;
		if (wide)
		{
			EmuConfig.CurrentAspectRatio = AspectRatioType::RAuto4_3_3_2;
			EmuConfig.CurrentCustomAspectRatio = ratio;
		}
		else
		{
			EmuConfig.CurrentAspectRatio = EmuConfig.GS.AspectRatio;
			EmuConfig.CurrentCustomAspectRatio = 0.0f;
		}
	}

	static u64 FrameAspectIdentity(bool wide)
	{
		const float ratio = wide ? s_wide_ratio.load(std::memory_order_relaxed) : 0.0f;
		u32 bits = 0;
		std::memcpy(&bits, &ratio, sizeof(bits));
		return (static_cast<u64>(bits) << 32) |
			(static_cast<u64>(EmuConfig.GS.AspectRatio) + 1) | (wide ? 0x100u : 0u);
	}

	static void ApplyVsyncRegs(const VsyncPayload& p)
	{
		std::memcpy(s_gs_regs, p.regset1, sizeof(p.regset1));
		std::memcpy(s_gs_regs + 0x1000, &p.csr, sizeof(p.csr));
		std::memcpy(s_gs_regs + 0x1010, &p.imr, sizeof(p.imr));
		std::memcpy(s_gs_regs + 0x1080, &p.siglblid, sizeof(p.siglblid));
	}



	static void DoTransfer(u32 path_and_flags, const u8* data, u32 qwords)
	{
		const u32 path = path_and_flags & 0xFF;
		const u32 index = (path == 1) ? 0 : (path == 2) ? 1 : 2;
		switch (index)
		{
			case 0: g_gs_renderer->Transfer<0>(data, qwords); break;
			case 1: g_gs_renderer->Transfer<1>(data, qwords); break;
			default: g_gs_renderer->Transfer<2>(data, qwords); break;
		}

		// Self-contained packet mode: every kzgsGifTransfer() call starts with a GIFtag. A tag left open at the end of
		// a packet (e.g. the IMAGE tag that ends a VIF DIRECT whose data comes in a later chunk, which PS2Recomp's
		// VIF1 re-wraps in a synthesized IMAGE tag) is dropped instead of swallowing the next packet's tag as data.
		// The TRXDIR image transfer itself (m_tr) keeps its progress, so the re-wrapped data continues it.
		if (s_self_contained_packets && (path_and_flags & TRANSFER_END_OF_PACKET))
		{
			GIFPath& gp = g_gs_renderer->m_path[index];
			if (gp.nloop != 0)
				gp.nloop = 0;
		}
	}

	// Copies the current output texture 1:1 through a CPU download texture. Unlike GSSaveSnapshotToMemory it neither
	// creates nor recycles a render target, so taking a capture does not change the texture pool (and with it what later
	// frames render when a pass reuses a pooled texture that was not fully overwritten).
	static bool ReadbackCurrent(std::vector<u32>& pixels, u32& w, u32& h)
	{
		GSTexture* const current = g_gs_device ? g_gs_device->GetCurrent() : nullptr;
		if (!current || current->GetFormat() != GSTexture::Format::Color)
			return false;
		w = static_cast<u32>(current->GetWidth());
		h = static_cast<u32>(current->GetHeight());
		std::unique_ptr<GSDownloadTexture> dl(g_gs_device->CreateDownloadTexture(w, h, GSTexture::Format::Color));
		if (!dl)
			return false;
		const GSVector4i rc(0, 0, static_cast<int>(w), static_cast<int>(h));
		dl->CopyFromTexture(rc, current, rc, 0);
		dl->Flush();
		if (!dl->Map(rc))
			return false;
		pixels.resize(static_cast<size_t>(w) * h);
		StringUtil::StrideMemCpy(pixels.data(), w * sizeof(u32), dl->GetMapPointer(), dl->GetMapPitch(), w * sizeof(u32), h);
		dl->Unmap();
		return true;
	}

	static void DoReadback(ReadbackRequest* req)
	{
		u32 w = 0, h = 0;
		std::vector<u32> pixels;
		if (req->present_w > 0 && req->present_h > 0)
		{
			const auto result = kzgs::Fsr1ReadPresented(pixels, w, h,
				static_cast<u32>(req->present_w), static_cast<u32>(req->present_h));
			if (result == kzgs::Fsr1ReadbackResult::Unavailable)
				req->ok = GSSaveSnapshotToMemory(static_cast<u32>(req->present_w), static_cast<u32>(req->present_h), true, false, &w, &h, &pixels) && w > 0 && h > 0;
			else
				req->ok = result == kzgs::Fsr1ReadbackResult::Success;
		}
		else
			req->ok = ReadbackCurrent(pixels, w, h) && w > 0 && h > 0;
		if (req->ok)
		{
			req->rgba->resize(static_cast<size_t>(w) * h * 4);
			std::memcpy(req->rgba->data(), pixels.data(), req->rgba->size());
			*req->width = static_cast<int>(w);
			*req->height = static_cast<int>(h);
		}
		else
		{
			req->rgba->clear();
			*req->width = *req->height = 0;
		}
	}

	// kzgsBurstArm: frames captured on the GS thread right after each vsync merge.
	static std::atomic<int> s_burst_left{0};
	static std::atomic<int> s_burst_pw{0}, s_burst_ph{0};
	static std::atomic<bool> s_burst_vulkan{false};
	static std::vector<KzgsBurstFrame> s_burst_frames;
	static std::mutex s_burst_mutex;
	static KzgsBurstCapturePoint s_burst_point = KzgsBurstCapturePoint::Unavailable;
	static u64 s_vsync_seq = 0;
	static int s_cur_field = 0;
	// KZGS_STATS=1: frame-queue statistics on stderr every 600 frames (queue depth after each push, time the producer was held
	// back by the frame throttle, push -> GS-thread-done latency of each frame). Costs a clock read per frame when on.
	static const bool s_stats_on = []() {
		const char* v = std::getenv("KZGS_STATS");
		return v && *v && *v != '0';
	}();
	static std::atomic<s64> s_stat_push_ns[64];
	static std::atomic<u64> s_stat_push_count{0};
	static std::atomic<u64> s_stat_hist[8];
	static std::atomic<s64> s_stat_throttle_ns{0};
	static s64 s_stat_lat_sum = 0, s_stat_lat_max = 0, s_stat_frames = 0;
	static inline s64 StatNowNs()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	// KZGS_PRESENT_LOG=<file>: one line per frame that reached the GS thread: time the GS vsync finished (QPC ns), field, GS vsync duration (us).
	static std::vector<std::array<long long, 3>> s_present_log;
	static const char* const s_present_log_path = std::getenv("KZGS_PRESENT_LOG");

	static void FillBurstInspect(KzgsBurstFrame& f)
	{
		f.scanmask = kzgs::ScanmaskUsed();
		f.tcInfo = kzgs::DescribeTargets();
		if (g_gs_renderer)
		{
			const auto& pc = g_gs_renderer->PCRTCDisplays.PCRTCDisplays;
			f.rc[0] = pc[0].framebufferRect.y; f.rc[1] = pc[0].framebufferRect.w; f.rc[2] = pc[1].framebufferRect.y; f.rc[3] = pc[1].framebufferRect.w;
			f.rc[4] = pc[0].displayRect.y; f.rc[5] = pc[0].displayRect.w; f.rc[6] = pc[1].displayRect.y; f.rc[7] = pc[1].displayRect.w;
			f.gameDeint = ((pc[0].prevFramebufferOffsets.y != pc[0].framebufferOffsets.y) != (pc[1].prevFramebufferOffsets.y != pc[1].framebufferOffsets.y)) ? 1 : 0;
		}
	}

	// Present-time capture (kzgsBurstArm with presentWidth < 0): called from the swap chain's Present hook on the GS thread.
	static void BurstPresentSink(const uint8_t* rgba, int w, int h)
	{
		if (s_burst_left.load(std::memory_order_acquire) <= 0)
			return;
		KzgsBurstFrame f;
		f.field = s_cur_field;
		f.seq = s_vsync_seq + 1;
		FillBurstInspect(f);
		f.width = w;
		f.height = h;
		f.rgba.assign(rgba, rgba + static_cast<size_t>(w) * h * 4);
		std::lock_guard<std::mutex> lock(s_burst_mutex);
		s_burst_frames.push_back(std::move(f));
		s_burst_left.fetch_sub(1, std::memory_order_release);
	}

	static void BurstCaptureAfterVsync(int field)
	{
		KzgsBurstFrame f;
		f.field = field;
		f.seq = s_vsync_seq;
		FillBurstInspect(f);
		ReadbackRequest req;
		req.rgba = &f.rgba;
		req.width = &f.width;
		req.height = &f.height;
		const int presentWidth = s_burst_pw.load(std::memory_order_relaxed);
		const int presentHeight = s_burst_ph.load(std::memory_order_relaxed);
		req.present_w = presentWidth < 0 && g_gs_device ? g_gs_device->GetWindowWidth() : presentWidth;
		req.present_h = presentHeight < 0 && g_gs_device ? g_gs_device->GetWindowHeight() : presentHeight;
		DoReadback(&req);
		std::lock_guard<std::mutex> lock(s_burst_mutex);
		if (req.ok)
			s_burst_frames.push_back(std::move(f));
		s_burst_left.fetch_sub(1, std::memory_order_release);
	}

	// KZGS_FAKE_FIFO_HZ=<hz>: measurement aid for hidden/headless windows, where Present(1) does not block. After each
	// presented frame the GS thread waits for the next free display slot (one frame per 1/hz s, grid fixed at the first
	// present), the way a blocking FIFO present behaves with one frame queued behind the front buffer.
	static void FakeFifoPresent()
	{
		static const double hz = []() {
			const char* v = std::getenv("KZGS_FAKE_FIFO_HZ");
			return v ? std::atof(v) : 0.0;
		}();
		if (hz <= 0.0)
			return;
		using clock = std::chrono::steady_clock;
		static const clock::time_point t0 = clock::now();
		static s64 last_slot = -1;
		const double period = 1.0 / hz;
		const double now = std::chrono::duration<double>(clock::now() - t0).count();
		s64 slot = static_cast<s64>(std::ceil(now / period));
		if (slot <= last_slot)
			slot = last_slot + 1;
		last_slot = slot;
		const auto until = t0 + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(slot * period));
		// Windows sleeps in 1-15 ms steps: sleep to 2 ms before the slot, spin the rest.
		std::this_thread::sleep_until(until - std::chrono::milliseconds(2));
		while (clock::now() < until)
			_mm_pause();
	}

	// kzgsSetPresentPacing: hold a frame that arrives less than one period after the previous present (see
	// kzgs_pacing.h). Runs on the GS thread before GSvsync, so the hold lands before the swap-chain Present. External
	// frame generation (Lossless Scaling) interpolates between captured frames and shows uneven spacing as judder.
	static std::atomic<double> s_pacing_hz{0.0};
	static void EvenPacePresent()
	{
		using clock = std::chrono::steady_clock;
		static s64 last_ns = 0;
		const double hz = s_pacing_hz.load(std::memory_order_relaxed);
		if (hz <= 0.0)
		{
			last_ns = 0;
			return;
		}
		const s64 period_ns = static_cast<s64>(1.0e9 / hz);
		const s64 until_ns = kzgs::PacingHoldUntilNs(last_ns, StatNowNs(), period_ns);
		// Never hold while another frame waits behind this one (s_queued_frames counts this frame too): the GS is
		// already behind, and with the queue full the VIF1 worker drops the next VSync's presentation, which turns a
		// short hold into a whole-frame gap (measured on SCES-52004 chapter 1 at 60 fps).
		const auto behind = []() { return s_queued_frames.load(std::memory_order_acquire) > 1; };
		if (until_ns && !behind())
		{
			const clock::time_point until{std::chrono::duration_cast<clock::duration>(std::chrono::nanoseconds(until_ns))};
			// Sleep in 1 ms steps to 2 ms before the target (re-checking the queue), then spin the rest.
			while (!behind() && clock::now() < until - std::chrono::milliseconds(2))
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			while (!behind() && clock::now() < until)
				_mm_pause();
		}
		last_ns = StatNowNs();
	}

	// Test aid emulating an external frame limiter (RivaTuner/RTSS, the driver's limiter): those cap by blocking inside the
	// game's Present call. KZ_TEST_PRESENT_FPS=<fps>: successive presents are at least 1/fps apart (sleep, then spin the last
	// 2 ms, like RTSS). KZ_TEST_PRESENT_SLEEP_US=<us>: a plain sleep of that length per present. KZ_TEST_PRESENT_STALL=<n>,<ms>:
	// every n-th present additionally blocks for <ms> (a hitch). Called on the GS thread after each presented frame.
	static void ExternalCapPresent()
	{
		struct Cfg
		{
			double fps = 0.0;
			long sleep_us = 0;
			long stall_every = 0;
			long stall_ms = 0;
		};
		static const Cfg cfg = []() {
			Cfg c;
			if (const char* v = std::getenv("KZ_TEST_PRESENT_FPS"))
				c.fps = std::atof(v);
			if (const char* v = std::getenv("KZ_TEST_PRESENT_SLEEP_US"))
				c.sleep_us = std::atol(v);
			if (const char* v = std::getenv("KZ_TEST_PRESENT_STALL"))
				std::sscanf(v, "%ld,%ld", &c.stall_every, &c.stall_ms);
			return c;
		}();
		if (cfg.fps <= 0.0 && cfg.sleep_us <= 0 && cfg.stall_every <= 0)
			return;
		using clock = std::chrono::steady_clock;
		static clock::time_point next = clock::now();
		static long count = 0;
		if (cfg.fps > 0.0)
		{
			next += std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / cfg.fps));
			if (clock::now() > next + std::chrono::milliseconds(50)) // far behind: don't try to catch up with a burst
				next = clock::now();
			std::this_thread::sleep_until(next - std::chrono::milliseconds(2));
			while (clock::now() < next)
				_mm_pause();
		}
		if (cfg.sleep_us > 0)
			std::this_thread::sleep_for(std::chrono::microseconds(cfg.sleep_us));
		if (cfg.stall_every > 0 && ++count % cfg.stall_every == 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(cfg.stall_ms));
	}

	static void GSThreadLoop()
	{
		u64 r = s_read_pos.load(std::memory_order_relaxed);
		for (;;)
		{
			u64 w = s_write_pos.load(std::memory_order_acquire);
			const bool was_idle = (w == r);
			const auto idle_t0 = was_idle && s_trace_fn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			while (w == r)
			{
				s_consumer_sleeping.store(1, std::memory_order_seq_cst);
				w = s_write_pos.load(std::memory_order_seq_cst);
				if (w != r)
					break;
				s_write_pos.wait(w, std::memory_order_acquire);
				w = s_write_pos.load(std::memory_order_acquire);
			}
			s_consumer_sleeping.store(0, std::memory_order_relaxed);
			if (was_idle && s_trace_fn)
				s_trace_idle_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - idle_t0).count();

			const CmdHeader hdr = *reinterpret_cast<const CmdHeader*>(s_ring + (r % RING_SIZE));
			const u8* payload = s_ring + (r % RING_SIZE) + sizeof(CmdHeader);
			bool quit = false;

			switch (hdr.cmd)
			{
				case Cmd::Wrap:
					break;

				case Cmd::Transfer:
					if (!s_gpu_upload_draw_active && s_gpu_timing_enabled.load(std::memory_order_relaxed) &&
						s_gpu_stage_timing_enabled.load(std::memory_order_relaxed))
					{
						g_gs_device->BeginGPUTimingStage(GSGPUTimingStage::UploadDraw);
						s_gpu_upload_draw_active = true;
					}
					if (s_trace_fn)
					{
						const auto start = std::chrono::steady_clock::now();
						DoTransfer(hdr.a, payload, hdr.b);
						s_trace_upload_draw_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
							std::chrono::steady_clock::now() - start).count();
					}
					else
					{
						DoTransfer(hdr.a, payload, hdr.b);
					}
					break;

				case Cmd::Vsync:
				{
					if (s_gpu_upload_draw_active)
					{
						g_gs_device->EndGPUTimingStage(GSGPUTimingStage::UploadDraw);
						s_gpu_upload_draw_active = false;
					}
					kzgs::Fsr1InvalidateCapture();
					ApplyVsyncRegs(*reinterpret_cast<const VsyncPayload*>(payload));
					Trace(2, static_cast<u32>(s_trace_idle_ns / 1000)); // idle time (us) since the previous frame
					s_trace_idle_ns = 0;
					Trace(10, TraceMicroseconds(s_trace_upload_draw_ns));
					s_trace_upload_draw_ns = 0;
					Trace(3);
					EvenPacePresent(); // before the present-log timer: a pacing hold is not GS vsync work
					LARGE_INTEGER t0, t1, fq;
					if (s_present_log_path) QueryPerformanceCounter(&t0);
					s_cur_field = static_cast<int>(hdr.a);
					ApplyFrameAspect((hdr.b & 2u) != 0);
					kzgs::TemporalBeginVsync(reinterpret_cast<const VsyncPayload*>(payload)->temporal,
						FrameAspectIdentity((hdr.b & 2u) != 0));
					kzgs::ProviderBeginVsync();
					GSvsync(hdr.a, (hdr.b & 1u) != 0);
					kzgs::ProviderEndVsync();
					kzgs::TemporalEndVsync();
					PublishResolutionInfo();
					if (s_present_log_path)
					{
						QueryPerformanceCounter(&t1);
						QueryPerformanceFrequency(&fq);
						// Split into whole seconds and remainder: ticks * 1e9 overflows 64 bits after ~15 minutes of uptime at 10 MHz.
						const long long ns = t1.QuadPart / fq.QuadPart * 1000000000ll + t1.QuadPart % fq.QuadPart * 1000000000ll / fq.QuadPart;
						s_present_log.push_back({ns, static_cast<long long>(hdr.a), static_cast<long long>((t1.QuadPart - t0.QuadPart) * 1000000ll / fq.QuadPart)});
					}
					FakeFifoPresent();
					ExternalCapPresent();
					if (s_stats_on)
					{
						const s64 lat = StatNowNs() - s_stat_push_ns[s_vsync_seq % 64].load(std::memory_order_acquire);
						s_stat_lat_sum += lat;
						s_stat_lat_max = std::max(s_stat_lat_max, lat);
						if (++s_stat_frames % 600 == 0)
						{
							std::fprintf(stderr, "[kzgs] frames %lld: push->done mean %.2f ms max %.2f ms; queued after push (1=none waiting) %llu %llu %llu %llu %llu+; producer held back %.1f ms\n",
							             static_cast<long long>(s_stat_frames), s_stat_lat_sum / 600 / 1e6, s_stat_lat_max / 1e6,
							             static_cast<unsigned long long>(s_stat_hist[1].exchange(0)), static_cast<unsigned long long>(s_stat_hist[2].exchange(0)),
							             static_cast<unsigned long long>(s_stat_hist[3].exchange(0)), static_cast<unsigned long long>(s_stat_hist[4].exchange(0)),
							             static_cast<unsigned long long>(s_stat_hist[5].exchange(0) + s_stat_hist[6].exchange(0) + s_stat_hist[7].exchange(0)),
							             s_stat_throttle_ns.exchange(0) / 1e6);
							s_stat_lat_sum = 0;
							s_stat_lat_max = 0;
						}
					}
					++s_vsync_seq;
					if ((s_burst_pw.load(std::memory_order_relaxed) >= 0 ||
						 s_burst_vulkan.load(std::memory_order_acquire)) &&
						s_burst_left.load(std::memory_order_acquire) > 0)
						BurstCaptureAfterVsync(static_cast<int>(hdr.a));
					Trace(4);
					s_queued_frames.fetch_sub(1, std::memory_order_acq_rel);
					s_queued_frames.notify_all();
				}
				break;

				case Cmd::WriteCSR:
					if (hdr.a & (1u << 9))
					{
						kzgs::TemporalReset(KZGS_TEMPORAL_RESET_GAME);
						kzgs::ProviderReset(KZGS_PROVIDER_RESET_GAME);
					}
					GSwriteCSR(hdr.a);
					break;

				case Cmd::SoftReset:
					if (hdr.a)
					{
						kzgs::TemporalReset(KZGS_TEMPORAL_RESET_GAME);
						kzgs::ProviderReset(KZGS_PROVIDER_RESET_GAME);
					}
					GSgifSoftReset(hdr.a);
					break;

				case Cmd::Reset:
					kzgs::Fsr1InvalidateCapture();
					kzgs::TemporalReset(KZGS_TEMPORAL_RESET_GAME);
					kzgs::ProviderReset(KZGS_PROVIDER_RESET_GAME);
					GSreset(true);
					break;

				case Cmd::Resize:
					kzgs::Fsr1InvalidateCapture();
					kzgs::TemporalReset(KZGS_TEMPORAL_RESET_SIZE);
					kzgs::ProviderReset(KZGS_PROVIDER_RESET_RESIZE);
					if (GSHasDisplayWindow())
						GSResizeDisplayWindow(hdr.a, hdr.b, g_gs_device->GetWindowScale());
					break;

				case Cmd::UpdateConfig:
				{
					u64 p;
					std::memcpy(&p, payload, sizeof(p));
					std::unique_ptr<KzgsConfigV1> cfg(reinterpret_cast<KzgsConfigV1*>(p));
					kzgs::TemporalConfigure(*cfg);
					kzgs::ProviderStop();
					kzgs::Fsr1Configure(false, 0);
					const Pcsx2Config::GSOptions opts = MakeOptions(*cfg);
					const bool vsync_changed = (opts.VsyncEnable != GSConfig.VsyncEnable);
					const bool restart_device = !opts.RestartOptionsAreEqual(GSConfig);
					if (restart_device)
					{
						kzgs::TemporalDeviceDestroying();
						kzgs::PresentCapture(nullptr);
					}
					ApplyGlobals(*cfg, opts);
					GSUpdateConfig(opts);
					if (restart_device)
						kzgs::TemporalDeviceCreated();
					kzgs::SmaaInstall();
					if (vsync_changed)
						GSSetVSyncMode(opts.VsyncEnable ? GSVSyncMode::FIFO : GSVSyncMode::Disabled, false);
					PublishUpscalerStatus(*cfg);
				}
				break;

				case Cmd::Sync:
				{
					u64 p;
					std::memcpy(&p, payload, sizeof(p));
					reinterpret_cast<SyncPoint*>(p)->Signal();
				}
				break;

				case Cmd::Readback:
				{
					u64 p;
					std::memcpy(&p, payload, sizeof(p));
					ReadbackRequest* req = reinterpret_cast<ReadbackRequest*>(p);
					DoReadback(req);
					req->sync.Signal();
				}
				break;

				case Cmd::Call:
				{
					u64 p;
					std::memcpy(&p, payload, sizeof(p));
					CallRequest* req = reinterpret_cast<CallRequest*>(p);
					req->fn();
					req->sync.Signal();
				}
				break;

				case Cmd::Quit:
					quit = true;
					break;
			}

			r += sizeof(CmdHeader) + hdr.size;
			s_read_pos.store(r, std::memory_order_seq_cst);
			if (s_notify_always || s_producer_waiting.load(std::memory_order_seq_cst))
				s_read_pos.notify_all();
			if (quit)
				break;
		}
	}

	struct OpenResult
	{
		SyncPoint sync;
		bool ok = false;
		std::string error;
	};

	static void GSThreadMain(KzgsConfigV1 cfg, OpenResult* result)
	{
		SetThreadDescription(GetCurrentThread(), L"kzgs GS thread");

		SetupFolders(cfg);
		const Pcsx2Config::GSOptions opts = MakeOptions(cfg);
		ApplyGlobals(cfg, opts);
		s_trace_idle_ns = 0;
		s_trace_upload_draw_ns = 0;
		s_gpu_upload_draw_active = false;
		InstallRenderTimingHooks();

		const std::string shader_probe = Path::Combine(EmuFolders::Resources, "shaders/dx11/tfx.fx");
		if (!FileSystem::FileExists(shader_probe.c_str()))
		{
			result->error = "GS shaders not found (expected " + shader_probe +
							"). Call kzgs_stage_resources() on the exe target or set KzgsConfig::resourcesDir.";
			result->sync.Signal();
			return;
		}

		kzgs::ClearLastError();
		kzgs::ProviderPrepare(cfg.upscaler, cfg.renderer == KzgsRenderer::Vulkan, &ReportProvider);
		kzgs::Fsr1InstallDeviceHooks(&ReportFsr1);
		const bool ok = GSopen(opts, opts.Renderer, s_gs_regs, opts.VsyncEnable ? GSVSyncMode::FIFO : GSVSyncMode::Disabled, false);
		if (!ok)
		{
			GSSetRenderTimingHooks({});
			kzgs::Fsr1RemoveDeviceHooks();
			kzgs::ProviderRemove();
			result->error = kzgs::GetLastError();
			if (result->error.empty())
				result->error = "GSopen failed";
			result->sync.Signal();
			return;
		}

		kzgs::TemporalStart(cfg);
		kzgs::SmaaInstall();
		PublishUpscalerStatus(cfg);
		result->ok = true;
		result->sync.Signal();
		result = nullptr; // owned by the opener, which has returned

		GSThreadLoop();

		kzgs::TemporalStop();
		kzgs::PresentCapture(nullptr);
		GSclose();
		GSSetRenderTimingHooks({});
		kzgs::Fsr1RemoveDeviceHooks();
		kzgs::ProviderRemove();
	}
} // namespace

namespace kzgs
{
	void ReportGpuPresent(float gpu_time)
	{
		if (!std::isfinite(gpu_time) || gpu_time <= 0.0f)
			return;
		const double gpu_time_us = static_cast<double>(gpu_time) * 1000.0;
		Trace(11, static_cast<u32>(std::clamp(
			gpu_time_us, 1.0, static_cast<double>(std::numeric_limits<u32>::max()))));
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------------------

static bool OpenImpl(const kz::host::NativeWindow& window, const KzgsConfigV1& cfg, uint8_t* privRegs, std::string* err)
{
	if (s_open.load())
	{
		if (err)
			*err = "kzgs is already open";
		return false;
	}
	if (!privRegs)
	{
		if (err)
			*err = "privRegs must point to a 0x2000-byte register block";
		return false;
	}
	std::string config_error;
	if (!ValidateUpscalerConfig(cfg, config_error))
	{
		if (err)
			*err = config_error;
		return false;
	}

	Log::SetHostOutputLevel(LOGLEVEL_INFO, LogCallback);

	if (!s_ring)
		s_ring = static_cast<u8*>(_aligned_malloc(RING_SIZE, 64));
	s_write_pos.store(0);
	s_read_pos.store(0);
	s_local_write = 0;
	s_queued_frames.store(0);
	ResetResolutionInfo();
	ResetUpscalerStatus();

	s_caller_regs = privRegs;
	std::memcpy(s_gs_regs, privRegs, sizeof(s_gs_regs));
	kzgs::SetRenderWindow(window);

	OpenResult result;
	s_gs_thread = std::thread(GSThreadMain, cfg, &result);
	result.sync.Wait();
	if (!result.ok)
	{
		s_gs_thread.join();
		if (err)
			*err = result.error;
		return false;
	}

	s_open.store(true);
	return true;
}

struct LegacyKzgsConfigV1 : KzgsConfig
{
	KzgsUpscaler upscaler = KzgsUpscaler::Off;
	int upscalerSharpening = 0;
	bool temporalDiagnostics = false;
};
static_assert(sizeof(LegacyKzgsConfigV1) < sizeof(KzgsConfigV1));

static bool ReadExtendedConfig(const void* config, size_t configSize, uint32_t version,
	KzgsConfigV1& extended, std::string* err)
{
	const bool legacySize = configSize == sizeof(LegacyKzgsConfigV1);
	const bool currentSize = configSize >= sizeof(KzgsConfigV1);
	const char* message = !config ? "extended configuration must not be null" :
		version != KZGS_CONFIG_VERSION_1 ? "unsupported extended configuration version" :
		!legacySize && !currentSize ? "extended configuration is too small" : nullptr;
	if (!message)
	{
		if (legacySize)
		{
			const LegacyKzgsConfigV1& legacy = *static_cast<const LegacyKzgsConfigV1*>(config);
			static_cast<KzgsConfig&>(extended) = static_cast<const KzgsConfig&>(legacy);
			extended.upscaler = legacy.upscaler;
			extended.upscalerSharpening = legacy.upscalerSharpening;
			extended.temporalDiagnostics = legacy.temporalDiagnostics;
		}
		else
		{
			extended = *static_cast<const KzgsConfigV1*>(config);
		}
		return true;
	}
	if (err)
		*err = message;
	return false;
}

bool kzgsOpen(const kz::host::NativeWindow& window, const KzgsConfig& cfg, uint8_t* privRegs, std::string* err)
{
	KzgsConfigV1 extended;
	static_cast<KzgsConfig&>(extended) = cfg;
	return OpenImpl(window, extended, privRegs, err);
}

bool kzgsOpenEx(const kz::host::NativeWindow& window, const void* config, size_t configSize, uint32_t version,
	uint8_t* privRegs, std::string* err)
{
	KzgsConfigV1 extended;
	if (!ReadExtendedConfig(config, configSize, version, extended, err))
		return false;
	return OpenImpl(window, extended, privRegs, err);
}

void kzgsClose()
{
	if (!s_open.load())
		return;
	Push(Cmd::Quit);
	s_gs_thread.join();
	if (s_present_log_path)
	{
		if (FILE* f = std::fopen(s_present_log_path, "w"))
		{
			std::fprintf(f, "ns,field,vsync_us\n");
			for (const auto& l : s_present_log)
				std::fprintf(f, "%lld,%lld,%lld\n", l[0], l[1], l[2]);
			std::fclose(f);
		}
	}
	s_open.store(false);
	s_caller_regs = nullptr;
	ResetResolutionInfo();
	ResetUpscalerStatus();
}

bool kzgsIsOpen()
{
	return s_open.load();
}

bool kzgsGetUpscalerStatus(KzgsUpscalerStatus& out)
{
	{
		std::lock_guard lock(s_upscaler_mutex);
		if (!s_open.load(std::memory_order_acquire))
			return false;
		out = s_upscaler_status;
	}
	if (kzgsIsTemporalUpscaler(out.requested))
	{
		out.temporalMissingInputs = KZGS_TEMPORAL_REQUIRED;
		KzgsTemporalDiagnostics diagnostics;
		if (kzgs::TemporalGetDiagnostics(diagnostics) &&
			diagnostics.providerId == static_cast<uint64_t>(out.requested) + 1)
		{
			out.temporalObserved = true;
			out.temporalValid = diagnostics.temporalValid;
			out.temporalFrameId = diagnostics.frameId;
			out.temporalValidInputs = diagnostics.validInputs;
			out.temporalMissingInputs = diagnostics.missingInputs;
			out.temporalInvalidInputs = diagnostics.invalidInputs;
			out.temporalInvalidReasons = diagnostics.invalidReasons;
		}
		if (out.reason == KzgsUpscalerReason::RequiredInputUnavailable)
		{
			const auto names = [](uint64_t mask) {
				static constexpr const char* inputNames[] = {
					"color", "depth", "motion", "jitter", "reactive", "composition",
					"camera", "frame_time", "world_color", "ui"
				};
				std::string result;
				for (size_t i = 0; i < std::size(inputNames); ++i)
				{
					if (mask & (UINT64_C(1) << i))
					{
						if (!result.empty())
							result += ',';
						result += inputNames[i];
					}
				}
				return result.empty() ? std::string("none") : result;
			};
			const std::string missing = names(out.temporalMissingInputs);
			const std::string invalid = names(out.temporalInvalidInputs);
			std::snprintf(out.providerMessage, sizeof(out.providerMessage),
				"temporal gate: missing=[%s] invalid=[%s] reasons=0x%llx observed=%u",
				missing.c_str(), invalid.c_str(), static_cast<unsigned long long>(out.temporalInvalidReasons),
				out.temporalObserved ? 1u : 0u);
		}
	}
	return true;
}

bool kzgsGetTemporalDiagnostics(KzgsTemporalDiagnostics& out)
{
	return s_open.load(std::memory_order_acquire) && kzgs::TemporalGetDiagnostics(out);
}

bool kzgsGetFsr3JitterState(KzgsFsr3JitterState& out)
{
	return s_open.load(std::memory_order_acquire) && kzgs::ProviderGetFsr3JitterState(out);
}

void kzgsGifTransfer(int path, const uint8_t* data, uint32_t qwords)
{
	if (!s_open.load(std::memory_order_relaxed) || !data || qwords == 0)
		return;
	const u32 p = static_cast<u32>(std::clamp(path, 1, 3));
	const u32 chunk_qw = MAX_TRANSFER_CHUNK / 16;
	while (qwords > 0)
	{
		const u32 n = std::min(qwords, chunk_qw);
		Push(Cmd::Transfer, p | ((n == qwords) ? TRANSFER_END_OF_PACKET : 0u), n, data, n * 16);
		data += static_cast<size_t>(n) * 16;
		qwords -= n;
	}
}

void kzgsSetWideRatio(float ratio)
{
	s_wide_ratio.store(ratio > 0.0f ? ratio : 0.0f, std::memory_order_relaxed);
}

extern std::atomic<bool> g_kzgs_show_fps; // shim/ImGuiShim.cpp

void kzgsSetShowFps(bool show)
{
	g_kzgs_show_fps.store(show, std::memory_order_relaxed);
}

void kzgsSetPresentPacing(double hz)
{
	s_pacing_hz.store(std::isfinite(hz) && hz > 0.0 ? hz : 0.0, std::memory_order_relaxed);
}

void kzgsVsyncTemporal(int field, bool regsWritten, bool wide, const KzgsTemporalGuestObservation* temporal)
{
	if (!s_open.load(std::memory_order_relaxed))
		return;

	VsyncPayload p{};
	std::memcpy(p.regset1, s_caller_regs, sizeof(p.regset1));
	std::memcpy(&p.csr, s_caller_regs + 0x1000, sizeof(p.csr));
	std::memcpy(&p.imr, s_caller_regs + 0x1010, sizeof(p.imr));
	std::memcpy(&p.siglblid, s_caller_regs + 0x1080, sizeof(p.siglblid));
	if (temporal)
		p.temporal = *temporal;

	// Frame pacing: don't let the game run more than N frames ahead of the GPU.
	s32 queued = s_queued_frames.fetch_add(1, std::memory_order_acq_rel) + 1;
	if (s_stats_on)
	{
		s_stat_push_ns[s_stat_push_count.fetch_add(1) % 64].store(StatNowNs(), std::memory_order_release);
		s_stat_hist[std::min<s32>(queued, 7)].fetch_add(1);
	}
	Push(Cmd::Vsync, static_cast<u32>(field & 1), (regsWritten ? 1u : 0u) | (wide ? 2u : 0u), &p, sizeof(p));
	Trace(9, static_cast<u32>(queued));
	const bool throttled = queued > s_max_queued_frames;
	if (throttled)
		Trace(5);
	const s64 throttle_t0 = (s_stats_on && queued > s_max_queued_frames) ? StatNowNs() : 0;
	while (queued > s_max_queued_frames)
	{
		s_queued_frames.wait(queued, std::memory_order_acquire);
		queued = s_queued_frames.load(std::memory_order_acquire);
	}
	if (throttle_t0)
		s_stat_throttle_ns.fetch_add(StatNowNs() - throttle_t0);
	if (throttled)
		Trace(6);
}

bool kzgsVsyncTryTemporal(int field, bool regsWritten, bool wide, const KzgsTemporalGuestObservation* temporal)
{
	if (!s_open.load(std::memory_order_relaxed))
		return true;
	if (s_queued_frames.load(std::memory_order_acquire) > s_max_queued_frames)
		return false;
	VsyncPayload p{};
	std::memcpy(p.regset1, s_caller_regs, sizeof(p.regset1));
	std::memcpy(&p.csr, s_caller_regs + 0x1000, sizeof(p.csr));
	std::memcpy(&p.imr, s_caller_regs + 0x1010, sizeof(p.imr));
	std::memcpy(&p.siglblid, s_caller_regs + 0x1080, sizeof(p.siglblid));
	if (temporal)
		p.temporal = *temporal;
	const s32 queued = s_queued_frames.fetch_add(1, std::memory_order_acq_rel) + 1;
	if (s_stats_on)
	{
		s_stat_push_ns[s_stat_push_count.fetch_add(1) % 64].store(StatNowNs(), std::memory_order_release);
		s_stat_hist[std::min<s32>(queued, 7)].fetch_add(1);
	}
	Push(Cmd::Vsync, static_cast<u32>(field & 1), (regsWritten ? 1u : 0u) | (wide ? 2u : 0u), &p, sizeof(p));
	Trace(9, static_cast<u32>(queued));
	return true;
}

void kzgsVsync(int field, bool regsWritten, bool wide)
{
	kzgsVsyncTemporal(field, regsWritten, wide, nullptr);
}

bool kzgsVsyncTry(int field, bool regsWritten, bool wide)
{
	return kzgsVsyncTryTemporal(field, regsWritten, wide, nullptr);
}

void kzgsWriteCSR(uint32_t csr)
{
	if (s_open.load(std::memory_order_relaxed))
		Push(Cmd::WriteCSR, csr);
}

void kzgsSoftReset(uint32_t mask)
{
	if (s_open.load(std::memory_order_relaxed))
		Push(Cmd::SoftReset, mask);
}

void kzgsReset()
{
	if (s_open.load(std::memory_order_relaxed))
		Push(Cmd::Reset);
}

void kzgsResize(int width, int height)
{
	if (s_open.load(std::memory_order_relaxed) && width > 0 && height > 0)
		Push(Cmd::Resize, static_cast<u32>(width), static_cast<u32>(height));
}

bool kzgsGetResolutionInfo(KzgsResolutionInfo& out)
{
	for (;;)
	{
		const u32 before = s_resolution_sequence.load(std::memory_order_acquire);
		if (before & 1u)
			continue;
		KzgsResolutionInfo current;
		current.renderWidth = s_render_width.load(std::memory_order_relaxed);
		current.renderHeight = s_render_height.load(std::memory_order_relaxed);
		current.outputWidth = s_output_width.load(std::memory_order_relaxed);
		current.outputHeight = s_output_height.load(std::memory_order_relaxed);
		const u32 after = s_resolution_sequence.load(std::memory_order_acquire);
		if (before != after)
			continue;
		if (current.renderWidth <= 0 || current.renderHeight <= 0 ||
		    current.outputWidth <= 0 || current.outputHeight <= 0)
			return false;
		out = current;
		return true;
	}
}

static bool UpdateConfigImpl(const KzgsConfigV1& cfg, std::string* err)
{
	if (!s_open.load(std::memory_order_relaxed))
	{
		if (err)
			*err = "kzgs is not open";
		return false;
	}
	std::string error;
	if (!ValidateUpscalerConfig(cfg, error))
	{
		if (err)
			*err = error;
		return false;
	}
	PushPtr(Cmd::UpdateConfig, new KzgsConfigV1(cfg));
	return true;
}

void kzgsUpdateConfig(const KzgsConfig& cfg)
{
	KzgsConfigV1 extended;
	static_cast<KzgsConfig&>(extended) = cfg;
	UpdateConfigImpl(extended, nullptr);
}

bool kzgsUpdateConfigEx(const void* config, size_t configSize, uint32_t version, std::string* err)
{
	KzgsConfigV1 extended;
	if (!ReadExtendedConfig(config, configSize, version, extended, err))
		return false;
	return UpdateConfigImpl(extended, err);
}

void kzgsSync()
{
	if (!s_open.load(std::memory_order_relaxed))
		return;
	SyncPoint sp;
	PushPtr(Cmd::Sync, &sp);
	sp.Wait();
}

bool kzgsDebugInjectDeviceLoss()
{
	if (!s_open.load(std::memory_order_relaxed))
		return false;
	bool injected = false;
	kzgs::RunOnGSThread([&injected] {
		kzgs::TemporalReset(KZGS_TEMPORAL_RESET_DEVICE);
		injected = kzgs::InjectD3D12DeviceLoss();
	});
	return injected;
}

bool kzgsReadback(std::vector<uint8_t>& rgba, int& width, int& height, int presentWidth, int presentHeight)
{
	if (!s_open.load(std::memory_order_relaxed))
		return false;
	ReadbackRequest req;
	req.rgba = &rgba;
	req.width = &width;
	req.height = &height;
	req.present_w = presentWidth;
	req.present_h = presentHeight;
	PushPtr(Cmd::Readback, &req);
	req.sync.Wait();
	return req.ok;
}

void kzgs::RunOnGSThread(std::function<void()> fn)
{
	if (!s_open.load(std::memory_order_relaxed))
		return;
	CallRequest req;
	req.fn = std::move(fn);
	PushPtr(Cmd::Call, &req);
	req.sync.Wait();
}

void kzgsSetLogCallback(KzgsLogFn fn)
{
	s_log_fn = fn;
}

void kzgsSetTraceHook(KzgsTraceFn fn)
{
	s_trace_fn = fn;
}

void kzgsSetGpuTimingEnabled(bool enabled)
{
	s_gpu_timing_enabled.store(enabled, std::memory_order_relaxed);
	kzgs::RunOnGSThread([enabled] {
		GSConfig.OsdShowGPU = enabled;
		if (g_gs_device)
			g_gs_device->SetGPUTimingEnabled(enabled);
		InstallRenderTimingHooks();
	});
}

void kzgsSetGpuStageTimingEnabled(bool enabled)
{
	s_gpu_stage_timing_enabled.store(enabled, std::memory_order_relaxed);
	kzgs::RunOnGSThread([] { InstallRenderTimingHooks(); });
}

void kzgsBurstArm(int count, int presentWidth, int presentHeight)
{
	{
		std::lock_guard<std::mutex> lock(s_burst_mutex);
		s_burst_frames.clear();
		s_burst_pw.store(presentWidth, std::memory_order_relaxed);
		s_burst_ph.store(presentHeight, std::memory_order_relaxed);
		s_burst_vulkan.store(false, std::memory_order_release);
		s_burst_left.store(std::max(count, 0), std::memory_order_release);
		s_burst_point = presentWidth < 0 ? KzgsBurstCapturePoint::Unavailable :
			presentWidth > 0 && presentHeight > 0 ? KzgsBurstCapturePoint::PresentedOutput :
			KzgsBurstCapturePoint::GsInternal;
	}
	if (presentWidth < 0 && count > 0)
		kzgs::RunOnGSThread([] {
			const bool backbuffer = kzgs::PresentCapture(&BurstPresentSink) ||
				kzgs::PresentCaptureD3D12(&BurstPresentSink);
			std::lock_guard<std::mutex> lock(s_burst_mutex);
			if (backbuffer)
				s_burst_point = KzgsBurstCapturePoint::SwapchainBackbuffer;
			else
			{
				if (kzgs::Fsr1CanCapture())
				{
					s_burst_vulkan.store(true, std::memory_order_release);
					s_burst_point = KzgsBurstCapturePoint::PresentationRecomposition;
				}
				else
				{
					Console.Error("kzgs: swap-chain capture is unavailable on the active renderer");
					s_burst_left.store(0, std::memory_order_release);
				}
			}
		});
}

const char* kzgsBurstCapturePointName(KzgsBurstCapturePoint point)
{
	switch (point)
	{
		case KzgsBurstCapturePoint::GsInternal: return "gs_internal_burst";
		case KzgsBurstCapturePoint::PresentedOutput: return "presented_output";
		case KzgsBurstCapturePoint::SwapchainBackbuffer: return "swapchain_backbuffer";
		case KzgsBurstCapturePoint::PresentationRecomposition: return "presentation_recomposition";
		case KzgsBurstCapturePoint::Unavailable: return "unavailable";
	}
	return "unavailable";
}

bool kzgsBurstTakeEx(std::vector<KzgsBurstFrame>& out, KzgsBurstCapturePoint& point)
{
	if (s_burst_left.load(std::memory_order_acquire) > 0)
		return false;
	if (s_burst_pw.load(std::memory_order_relaxed) < 0)
		kzgs::RunOnGSThread([] {
			kzgs::PresentCapture(nullptr);
			kzgs::PresentCaptureD3D12(nullptr);
			s_burst_vulkan.store(false, std::memory_order_release);
		});
	std::lock_guard<std::mutex> lock(s_burst_mutex);
	out = std::move(s_burst_frames);
	s_burst_frames.clear();
	point = s_burst_point;
	return true;
}

bool kzgsBurstTake(std::vector<KzgsBurstFrame>& out)
{
	KzgsBurstCapturePoint ignored;
	return kzgsBurstTakeEx(out, ignored);
}
