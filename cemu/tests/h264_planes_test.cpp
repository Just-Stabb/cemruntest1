// patch 0271 (the opening movie in black and white): the H264 decoder's frame buffers kept for the texture cache
// (src/Cafe/OS/libs/h264_avc/H264OutputPlanes.cpp): a frame noted covers its Y and UV planes (so a texture made over either takes no
// graphic pack overwrite), buffers kept newest first and at most 64, a new movie (H264DECOpen) starts afresh; the log lines say a
// frame's layout and whether it carries colour, and a texture over a plane says which plane and which pack's rule was kept off.
// Built by run_h264_planes_test.sh against a Cemu tree with the patches applied; Cemu's logging is stubbed here (the lines kept).
#include "Cafe/OS/libs/h264_avc/H264OutputPlanes.h"
#include "Cemu/Logging/CemuLogging.h"

static std::vector<std::string> g_lines;
uint64 s_loggingFlagMask = ~0ULL;
bool cemuLog_log(LogType, std::string_view text)
{
	g_lines.emplace_back(text);
	return true;
}
bool cemuLog_log(LogType, std::u8string_view text)
{
	g_lines.emplace_back((const char*)text.data(), text.size());
	return true;
}
void cemuLog_writeLineToLog(std::string_view, bool, bool) {}

static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool Has(const std::string& s)
{
	return std::any_of(g_lines.begin(), g_lines.end(), [&](const std::string& l) { return l.find(s) != std::string::npos; });
}

int main()
{
	using namespace H264;
	// a 1920x1088 frame (the game's layout: bytes per row 2048, UV at 2048 * 1088)
	constexpr uint32 W = 1920, H = 1088, P = 2048, BUF = 0x5A000000, SIZE = P * H + P * (H / 2);
	OutputPlanes_Reset();
	CHECK(!OutputPlanes_Contains(BUF));
	OutputPlanes_Note(BUF, SIZE);
	uint32 start = 0;
	CHECK(OutputPlanes_Contains(BUF, &start) && start == BUF);                    // the Y plane
	CHECK(OutputPlanes_Contains(BUF + P * H, &start) && start == BUF);            // the UV plane
	CHECK(OutputPlanes_Contains(BUF + SIZE - 1) && !OutputPlanes_Contains(BUF + SIZE) && !OutputPlanes_Contains(BUF - 1));
	OutputPlanes_Note(BUF, 16);                                                   // the same buffer again: kept at its full size
	CHECK(OutputPlanes_Contains(BUF + SIZE - 1));
	// at most 64 buffers, the oldest dropped
	for (uint32 i = 1; i <= 64; i++)
		OutputPlanes_Note(BUF + i * 0x400000, SIZE);
	CHECK(!OutputPlanes_Contains(BUF) && OutputPlanes_Contains(BUF + 0x400000) && OutputPlanes_Contains(BUF + 64 * 0x400000 + P * H));
	// the frame's log: colour, grey, dark
	std::vector<uint8> y(P * (H + 32), 0x80), uv(P * ((H + 32) / 2), 0x80);   // room for the taller layouts below
	OutputPlanes_Reset();
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H, P);
	CHECK(Has("H264 (0271): frame 1 to 0x5a000000: 1920x1088 (bytes per row 2048), UV plane at +0x220000") &&
		Has("the decoder's frame has (almost) no colour"));
	for (size_t i = 0; i < uv.size(); i += 2)
		uv[i] = 0x30, uv[i + 1] = 0xC0;                                             // a blue-less, red-ish picture
	g_lines.clear();
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H + 16, P);                // a new layout: logged
	CHECK(Has("frame 1 to 0x5a000000: 1920x1104") && Has("chroma distance from grey U 80.0 V 64.0: the decoder's frame is in colour"));
	g_lines.clear();
	for (uint32 f = 2; f <= 29; f++)
		OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H + 16, P);            // the same layout: quiet until frame 30
	CHECK(g_lines.empty());
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H + 16, P);
	CHECK(g_lines.size() == 1 && Has("frame 30 to"));
	std::fill(y.begin(), y.end(), 0x08), std::fill(uv.begin(), uv.end(), 0x80);
	g_lines.clear();
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H, P);
	CHECK(Has("luma mean 8.0") && Has("a dark frame"));
	// at most 40 frame lines a movie
	for (uint32 i = 0; i < 100; i++)
		OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, (i & 1) ? H : H + 16, P);
	g_lines.clear();
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H + 32, P);
	CHECK(g_lines.empty());
	OutputPlanes_Reset();                                                         // a new movie: logged again
	OutputPlanes_LogFrame(BUF, y.data(), uv.data(), W, H, P);
	CHECK(g_lines.size() == 1);
	// the texture cache's line: the plane, the pack's rule kept off; each (address, format) once
	g_lines.clear();
	OutputPlanes_LogTexture(BUF + P * H, BUF, 0x007, W / 2, H / 2, 1024, 1, "Graphics Settings");
	CHECK(Has("H264 (0271): a texture over the decoder's frame buffer 0x5a000000 (+0x220000: the UV plane): format 0x007 960x544 pitch 1024 "
		"tile mode 1; graphic pack \"Graphics Settings\": its TextureRedefine matched it and was kept off"));
	OutputPlanes_LogTexture(BUF + P * H, BUF, 0x007, W / 2, H / 2, 1024, 1, "Graphics Settings");
	CHECK(g_lines.size() == 1);
	OutputPlanes_LogTexture(BUF, BUF, 0x001, W, H, 2048, 1, "");
	CHECK(g_lines.size() == 2 && Has("(+0x0: the Y plane): format 0x001 1920x1088 pitch 2048 tile mode 1; no graphic pack rule matches it"));
	printf("h264_planes_test: %d checks, %d failed\n", g_checks, g_failed);
	printf("0271: the decoder's frame buffers (Y and UV planes) noted for the texture cache (newest 64, a new movie afresh); the frame log "
		"(layout, colour / grey / dark, at a layout change, frame 30, every 600th, 40 a movie) and the texture log (the plane, the pack's "
		"rule kept off, once per address and format)\n");
	return g_failed ? 1 : 0;
}
