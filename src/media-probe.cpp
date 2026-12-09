#include "media-probe.hpp"

#include <obs-module.h>
#include <plugin-support.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

/*
 * Minimal views of FFmpeg structs: only leading members that have kept their
 * place from FFmpeg 6.1 through 8.0 (OBS 30.2 .. 33.0).
 */
namespace {
struct Rational {
	int num, den;
};
struct FmtCtx {
	const void *av_class, *iformat, *oformat;
	void *priv_data, *pb;
	int ctx_flags;
	unsigned int nb_streams;
	struct Stream **streams;
};
struct Stream {
	const void *av_class;
	int index, id;
	void *codecpar, *priv_data;
	Rational time_base;
};
struct Packet {
	void *buf;
	int64_t pts, dts;
	uint8_t *data;
	int size, stream_index, flags;
	void *side_data;
	int side_data_elems;
	int64_t duration;
};
const int64_t NOPTS = (int64_t)0x8000000000000000ULL;
enum { MEDIA_VIDEO = 0, MEDIA_AUDIO = 1 };

struct Api {
	int (*open_input)(FmtCtx **, const char *, const void *, void **) = nullptr;
	void (*close_input)(FmtCtx **) = nullptr;
	int (*find_best_stream)(FmtCtx *, int, int, int, const void **, int) = nullptr;
	int (*read_frame)(FmtCtx *, Packet *) = nullptr;
	Packet *(*packet_alloc)(void) = nullptr;
	void (*packet_unref)(Packet *) = nullptr;
	void (*packet_free)(Packet **) = nullptr;
	bool ok = false;
};

#ifdef _WIN32
HMODULE find_module(const wchar_t *base)
{
	/* the major version follows FFmpeg's; take whichever OBS has loaded */
	for (int v = 65; v >= 58; v--) {
		wchar_t name[32];
		swprintf(name, 32, L"%ls-%d.dll", base, v);
		if (HMODULE m = GetModuleHandleW(name))
			return m;
	}
	return nullptr;
}

template<typename T> void load(HMODULE m, T &fn, const char *name)
{
	fn = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
}
#endif

const Api &api()
{
	static Api a = [] {
		Api r;
#ifdef _WIN32
		HMODULE fmt = find_module(L"avformat");
		HMODULE codec = find_module(L"avcodec");
		load(fmt, r.open_input, "avformat_open_input");
		load(fmt, r.close_input, "avformat_close_input");
		load(fmt, r.find_best_stream, "av_find_best_stream");
		load(fmt, r.read_frame, "av_read_frame");
		load(codec, r.packet_alloc, "av_packet_alloc");
		load(codec, r.packet_unref, "av_packet_unref");
		load(codec, r.packet_free, "av_packet_free");
#endif
		r.ok = r.open_input && r.close_input && r.find_best_stream && r.read_frame && r.packet_alloc &&
		       r.packet_unref && r.packet_free;
		return r;
	}();
	return a;
}
} // namespace

bool ProbeMedia(const std::string &path, double fps, MediaInfo &out, const std::atomic<bool> *cancel)
{
	const Api &a = api();
	if (!a.ok || fps <= 0.0) {
		obs_log(LOG_WARNING, "[probe] FFmpeg libraries not available");
		return false;
	}
	FmtCtx *ctx = nullptr;
	if (a.open_input(&ctx, path.c_str(), nullptr, nullptr) < 0 || !ctx)
		return false;
	const int vi = a.find_best_stream(ctx, MEDIA_VIDEO, -1, -1, nullptr, 0);
	const int ai = a.find_best_stream(ctx, MEDIA_AUDIO, -1, -1, nullptr, 0);
	if (vi < 0 || (unsigned)vi >= ctx->nb_streams) {
		a.close_input(&ctx);
		return false;
	}
	const Rational vtb = ctx->streams[vi]->time_base;
	const Rational atb = ai >= 0 && (unsigned)ai < ctx->nb_streams ? ctx->streams[ai]->time_base : Rational{0, 1};

	std::vector<int64_t> pts;
	int64_t a_first = INT64_MAX, a_end = INT64_MIN;
	Packet *pkt = a.packet_alloc();
	while (pkt && !(cancel && cancel->load(std::memory_order_relaxed)) && a.read_frame(ctx, pkt) >= 0) {
		if (pkt->stream_index == vi) {
			pts.push_back(pkt->pts != NOPTS ? pkt->pts : pkt->dts);
		} else if (pkt->stream_index == ai && pkt->pts != NOPTS) {
			a_first = std::min(a_first, pkt->pts);
			a_end = std::max(a_end, pkt->pts + pkt->duration);
		}
		a.packet_unref(pkt);
	}
	a.packet_free(&pkt);
	a.close_input(&ctx);

	out.frames = (int64_t)pts.size();
	out.tail.clear();
	if (!pts.empty() && vtb.den > 0) {
		std::sort(pts.begin(), pts.end());
		const int64_t first = pts.front();
		const double scale = (double)vtb.num / vtb.den * fps;
		const size_t keep = std::min<size_t>(pts.size(), 4096);
		for (size_t i = pts.size() - keep; i < pts.size(); i++)
			out.tail.push_back(llround((double)(pts[i] - first) * scale));
	}
	if (a_end > a_first && atb.den > 0)
		out.audio_span_sec = (double)(a_end - a_first) * atb.num / atb.den;
	return true;
}
