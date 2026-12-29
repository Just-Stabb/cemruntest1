// Patch 0241: updating and sharing the modpack and the exe (docs/modpack-sync.md; Smash4ModSync.h). No game, no Cemu: every PC is a
// folder here (its graphicPacks, its exe, its workspace). Checked:
//  - SHA-256 against its test vectors; the path checks (every bad kind refused, Confined refusing a link and "..": nothing outside written)
//  - the manifest: two PCs' packs compared (changed, added, removed, a pack on one PC only), its text's round trip, the digest equal once
//    the files are the same (and blind to where the folder is)
//  - deltas: a changed file's delta round trip (insertions, deletions, a change), a made-up RPX (zlib sections at two levels and a raw
//    one) expanded, rebuilt byte for byte, and its delta over the inflated sections far smaller than over the file
//  - the update: a guest's state -> the host's update -> Stage -> Commit: the guest's files and exe are the host's (the digest); Undo puts
//    them back, Undo again redoes; an exe with no close base refused with what is needed (never sent whole); an update made for other
//    files refused at Stage with nothing changed; a hand-made update with "..", an absolute path or a backslash refused at Stage
//  - an apply cut short (a child process killed in the middle of the swap): the next start's Recover puts every file back
//  - 0247 (the user's guest loading forever after an update: a second Cemu rolled the apply back under the running one, the exe left new):
//    the workspace's lock (re-entered by its thread, refused to another, let go when its process is killed); a second Cemu started during
//    an apply leaves the journal alone and waits, then reads the settings the first wrote; an apply killed at half its steps, after the
//    exe, at its pack switch (each: every file, the exe and the switch put back), after its commit line (finished, not undone); the check
//    after an apply (VerifyState): a pack off, a preset, the old files with the new exe (the user's), the exe, an extra pack on
//  - the transfer: host and guest endpoints over a lossy, reordering wire (15% lost): ask, offer, accept, download, stage, commit;
//    a transfer cut short and taken up again by a new endpoint (the part file and bitmap kept, the offer accepted before not asked again,
//    the chunks already here not fetched again); a match on the host pauses it
//  - the two-process room offer (run_modsync_test.sh's second run): a host process and a guest process over UDP on this machine, through
//    Smash4Net's Mux on channel CH_SYNC when the script builds it with GekkoNet (MODSYNC_WITH_MUX), else a plain UDP wire
#include "Cafe/Smash4/Smash4ModSync.h"
#ifdef MODSYNC_WITH_MUX
#include "Cafe/Smash4/Smash4Net.h"
#endif

#include <zlib.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <thread>

using namespace Smash4ModSync;
namespace fsys = std::filesystem;

static int s_fail = 0;
#define CHECK(c)                                                                 \
	do                                                                           \
	{                                                                            \
		if (!(c))                                                                \
		{                                                                        \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);             \
			s_fail++;                                                            \
		}                                                                        \
	} while (0)
#define CHECKW(c, w)                                                             \
	do                                                                           \
	{                                                                            \
		if (!(c))                                                                \
		{                                                                        \
			std::printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #c, std::string(w).c_str()); \
			s_fail++;                                                            \
		}                                                                        \
	} while (0)

static fsys::path s_tmp;
static uint64_t NowMs()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void WriteFile(const fsys::path& p, const Bytes& d)
{
	fsys::create_directories(p.parent_path());
	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	f.write((const char*)d.data(), (std::streamsize)d.size());
}
static void WriteText(const fsys::path& p, const std::string& t) { WriteFile(p, Bytes(t.begin(), t.end())); }
static Bytes ReadFile(const fsys::path& p)
{
	std::ifstream f(p, std::ios::binary);
	return Bytes((std::istreambuf_iterator<char>(f)), {});
}
static Bytes Rand(size_t n, uint32_t seed)
{
	std::mt19937 r(seed);
	Bytes b(n);
	for (auto& x : b)
		x = (uint8_t)r();
	return b;
}
// compressible made-up "code": words with repeats
static Bytes Code(size_t n, uint32_t seed)
{
	std::mt19937 r(seed);
	Bytes b;
	while (b.size() < n)
	{
		const uint32_t w = (r() % 64) * 0x01010101u ^ (r() % 7 == 0 ? r() : 0);
		for (int k = 0; k < 4; k++)
			b.push_back((uint8_t)(w >> (8 * k)));
	}
	b.resize(n);
	return b;
}
static Bytes Deflate(const Bytes& d, int level)
{
	uLongf n = compressBound((uLong)d.size());
	Bytes o(n);
	z_stream zs{};
	deflateInit2(&zs, level, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
	zs.next_in = (Bytef*)d.data();
	zs.avail_in = (uInt)d.size();
	zs.next_out = o.data();
	zs.avail_out = (uInt)o.size();
	deflate(&zs, Z_FINISH);
	o.resize(zs.total_out);
	deflateEnd(&zs);
	return o;
}
static void Be32(Bytes& b, size_t at, uint32_t v)
{
	b[at] = (uint8_t)(v >> 24);
	b[at + 1] = (uint8_t)(v >> 16);
	b[at + 2] = (uint8_t)(v >> 8);
	b[at + 3] = (uint8_t)v;
}
// a made-up RPX: an ELF header, sections .text (zlib 9), .data (zlib 6), .raw (not compressed), the section headers at the end
static Bytes MakeRpx(const Bytes& text, const Bytes& data, const Bytes& raw)
{
	Bytes f(0x40, 0);
	f[0] = 0x7F; f[1] = 'E'; f[2] = 'L'; f[3] = 'F'; f[4] = 1; f[5] = 2; f[6] = 1;
	struct S { uint32_t type, flags, off, size; };
	std::vector<S> secs = { { 0, 0, 0, 0 } };
	auto addZ = [&](const Bytes& d, int level) {
		const Bytes z = Deflate(d, level);
		S s{ 1, 0x08000000 | 6, (uint32_t)f.size(), (uint32_t)(z.size() + 4) };
		f.resize(f.size() + 4);
		Be32(f, s.off, (uint32_t)d.size());
		f.insert(f.end(), z.begin(), z.end());
		secs.push_back(s);
	};
	addZ(text, 9);
	addZ(data, 6);
	{
		S s{ 1, 2, (uint32_t)f.size(), (uint32_t)raw.size() };
		f.insert(f.end(), raw.begin(), raw.end());
		secs.push_back(s);
	}
	while (f.size() % 0x40)
		f.push_back(0);
	const uint32_t shoff = (uint32_t)f.size();
	for (const S& s : secs)
	{
		Bytes h(0x28, 0);
		Be32(h, 4, s.type);
		Be32(h, 8, s.flags);
		Be32(h, 0x10, s.off);
		Be32(h, 0x14, s.size);
		f.insert(f.end(), h.begin(), h.end());
	}
	Be32(f, 0x20, shoff);
	f[0x2E] = 0; f[0x2F] = 0x28;
	f[0x30] = 0; f[0x31] = (uint8_t)secs.size();
	return f;
}

// ---- a PC: its graphicPacks with one modpack (and an Extended Memory pack), its exe, its workspace ----
struct Pc
{
	fsys::path dir;
	Env env;
	Workspace ws;
	std::map<std::string, std::pair<bool, std::string>> switches;   // the settings' packs: on, presets
	PackSwitcher Switcher()
	{
		return [this](const PackSwitch& s, std::string& oldPresets, bool& was, std::string&) {
			auto& e = switches[s.name];
			was = e.first;
			oldPresets = e.second;
			if (!s.query)
				e = { s.enable, s.presets };
			return true;
		};
	}
};
static const Bytes s_text = Code(300000, 1), s_data = Code(90000, 2), s_raw = Rand(3000, 3);
static Pc MakePc(const std::string& name, const fsys::path& exeLoc = fsys::path())
{
	Pc pc;
	pc.dir = s_tmp / name;
	fsys::remove_all(pc.dir);
	const fsys::path gp = pc.dir / "graphicPacks";
	const fsys::path mod = gp / "Smash4Mods" / "Modpack";
	WriteText(mod / "rules.txt", "[Definition]\ntitleIds = 0005000010144F00\nname = Modpack\n");
	WriteFile(mod / "content/patch/data/fighter/mario/motion/body/a.bin", Rand(5000, 10));
	WriteFile(mod / "content/patch/data/fighter/mario/script/animcmd/body/game.bin", Rand(70000, 11));
	WriteFile(mod / "content/patch/data/sound/big.nus3bank", Rand(3u << 20, 12));
	WriteFile(mod / "content/patch/data/param/fighter_param.bin", Rand(20000, 13));
	WriteFile(mod / "content/patch/data/ui/old_only_here.bin", Rand(100, 14));
	WriteText(mod / "Thumbs.db", "junk");
	WriteText(gp / "Smash4Mods" / "ExtMem" / "rules.txt", "[Definition]\nname = Extended Memory\n[RAM]\n");
	pc.env.packsRoot = gp;
	PackSource m;
	m.name = "Super Smash Bros. for Wii U/Mods/Modpack";
	m.folder = "Smash4Mods/Modpack";
	m.configKey = "graphicPacks/Smash4Mods/Modpack/rules.txt";
	m.dir = mod;
	m.content = true;
	PackSource x;
	x.name = "Super Smash Bros. for Wii U/Mods/Extended Memory";
	x.folder = "Smash4Mods/ExtMem";
	x.configKey = "graphicPacks/Smash4Mods/ExtMem/rules.txt";
	x.dir = gp / "Smash4Mods" / "ExtMem";
	x.ram = true;
	pc.env.packs = { m, x };
	pc.env.exePath = exeLoc.empty() ? pc.dir / "mlc01/usr/title/0005000e/10144f00/code/cross_f.rpx" : exeLoc;
	pc.env.exeName = "cross_f.rpx";
	pc.env.exeWhere = "update";
	pc.env.titleId = 0x0005000010144F00ull;
	WriteFile(pc.env.exePath, MakeRpx(s_text, s_data, s_raw));
	pc.ws.dir = pc.dir / "smash4_modsync";
	pc.switches[m.name] = { true, "" };
	pc.switches[x.name] = { true, "" };
	return pc;
}
// the host's newer modpack: one file changed slightly (a delta), one new, one removed, a new big file, the exe's code changed
static void MakeHostNewer(Pc& h)
{
	const fsys::path mod = h.env.packs[0].dir;
	Bytes g = ReadFile(mod / "content/patch/data/fighter/mario/script/animcmd/body/game.bin");
	for (size_t i = 30000; i < 30040; i++)
		g[i] ^= 0x5A;
	g.insert(g.begin() + 50000, 77, 0x42);
	WriteFile(mod / "content/patch/data/fighter/mario/script/animcmd/body/game.bin", g);
	Bytes big = ReadFile(mod / "content/patch/data/sound/big.nus3bank");
	for (size_t i = 0; i < 64; i++)
		big[(1u << 20) + i] = 0xEE;
	WriteFile(mod / "content/patch/data/sound/big.nus3bank", big);
	WriteFile(mod / "content/patch/data/fighter/gyro/new file.bin", Rand(12000, 20));
	fsys::remove(mod / "content/patch/data/ui/old_only_here.bin");
	Bytes text = s_text;
	for (size_t i = 100000; i < 100200; i++)
		text[i] = (uint8_t)(i * 7);
	WriteFile(h.env.exePath, MakeRpx(text, s_data, s_raw));
}
static Manifest M(const Pc& pc)
{
	Manifest m;
	std::string why;
	CHECKW(BuildManifest(pc.env, m, why), why);
	return m;
}

static void TestSha()
{
	CHECK(Hex(Sha256((const uint8_t*)"abc", 3)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	CHECK(Hex(Sha256(nullptr, 0)) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
	const std::string m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	CHECK(Hex(Sha256((const uint8_t*)m.data(), m.size())) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
	Sha256Ctx c;
	const Bytes big(1000000, 'a');
	for (size_t i = 0; i < big.size(); i += 333)
		c.Update(big.data() + i, (std::min)((size_t)333, big.size() - i));
	CHECK(Hex(c.Final()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
	std::printf("sha256: ok\n");
}

static void TestPaths()
{
	for (const char* bad : { "", "/etc/passwd", "../x", "a/../../x", "a/./b", "a//b", "a\\b", "C:/x", "c:x", "a/b:stream", "con", "a/NUL.txt",
		"COM1", "lpt9.bin", "a/b ", "a/b.", "a\x01", "a?b", "a*b", "a|b" })
		CHECKW(!CheckRelPath(bad).empty(), bad);
	for (const char* good : { "content/patch/data/a.bin", "rules.txt", "a b/c d.bin", "data(us_en)/x", "fighter/gyro/new file.bin", "con2/x",
		"comx", ".hidden" })
		CHECKW(CheckRelPath(good).empty(), good);
	const fsys::path root = s_tmp / "paths" / "root", outside = s_tmp / "paths" / "outside";
	fsys::remove_all(s_tmp / "paths");
	fsys::create_directories(root / "ok");
	fsys::create_directories(outside);
	fsys::create_symlink(outside, root / "link");
	std::string why;
	CHECK(!Confined(root, "ok/file.bin", why).empty());
	CHECK(!Confined(root, "new/dir/file.bin", why).empty());
	CHECKW(Confined(root, "link/file.bin", why).empty(), "a symlinked folder");
	CHECKW(Confined(root, "../outside/file.bin", why).empty(), "..");
	WriteText(root / "ok" / "plain.txt", "x");
	CHECKW(Confined(root, "ok/plain.txt/inner", why).empty(), "a file used as a folder");
	std::printf("paths: ok\n");
}

static void TestManifest()
{
	Pc g = MakePc("m_guest"), h = MakePc("m_host");
	MakeHostNewer(h);
	const Manifest mg = M(g), mh = M(h);
	CHECK(mg.FileCount() == 7);                       // the two rules.txt and the modpack's 5 files (Thumbs.db left out)
	const Diff d = Compare(mg, mh);
	CHECK(d.exe);
	CHECK(d.changed.size() == 2);
	CHECK(d.added.size() == 1 && d.added[0].find("new file.bin") != std::string::npos);
	CHECK(d.removed.size() == 1 && d.removed[0].find("old_only_here") != std::string::npos);
	CHECK(d.packsAdded.empty() && d.packsRemoved.empty());
	Manifest back;
	std::string why;
	CHECKW(Manifest::Parse(mh.Text(), back, why), why);
	CHECK(back.Text() == mh.Text() && back.Digest() == mh.Digest());
	CHECK(mg.Digest() != mh.Digest());
	// the same files elsewhere: the same digest
	Pc g2 = MakePc("m_guest2");
	fsys::rename(g2.env.packs[0].dir, g2.env.packsRoot / "Smash4Mods" / "Modpack v2");
	g2.env.packs[0].dir = g2.env.packsRoot / "Smash4Mods" / "Modpack v2";
	g2.env.packs[0].folder = "Smash4Mods/Modpack v2";
	CHECK(M(g2).Digest() == mg.Digest());
	// a pack on only one PC
	Pc g3 = MakePc("m_guest3");
	g3.env.packs.pop_back();
	const Diff d3 = Compare(M(g3), mg);
	CHECK(d3.packsAdded.size() == 1 && d3.packsAdded[0].find("Extended Memory") != std::string::npos);
	// the hash cache: a second walk the same
	HashCache hc(s_tmp / "hc.txt");
	Manifest a, b;
	CHECK(BuildManifest(h.env, a, why, &hc));
	CHECK(BuildManifest(h.env, b, why, &hc));
	CHECK(a.Digest() == b.Digest() && a.Digest() == mh.Digest());
	std::printf("manifest: ok (%s)\n", d.Text(3).c_str());
}

static void TestDelta()
{
	Bytes base = Rand(200000, 30), t = base;
	t.erase(t.begin() + 1000, t.begin() + 1500);
	t.insert(t.begin() + 90000, 333, 7);
	for (size_t i = 150000; i < 150010; i++)
		t[i] ^= 1;
	const Signature s = MakeSignature(base.data(), base.size(), 2048);
	Signature s2;
	const Bytes se = s.Encode();
	CHECK(Signature::Decode(se.data(), se.size(), s2) && s2.weak == s.weak && s2.strong == s.strong);
	DeltaStats st;
	const Bytes d = MakeDelta(s, t.data(), t.size(), &st);
	Bytes out;
	std::string why;
	CHECKW(ApplyDelta(base.data(), base.size(), d.data(), d.size(), out, why), why);
	CHECK(out == t);
	CHECK(st.literal < 12000);
	// a damaged delta is refused, never read past
	Bytes bad = d;
	bad[1] = 0xFF;
	bad[2] = 0xFF;
	ApplyDelta(base.data(), base.size(), bad.data(), bad.size(), out, why);
	// the made-up RPX
	const Bytes a = MakeRpx(s_text, s_data, s_raw);
	Bytes text2 = s_text;
	for (size_t i = 100000; i < 100200; i++)
		text2[i] = (uint8_t)(i * 7);
	const Bytes b = MakeRpx(text2, s_data, s_raw);
	Bytes ea, eb, rb;
	std::vector<RpxSeg> lb;
	CHECK(RpxExpand(a.data(), a.size(), ea, nullptr));
	CHECK(RpxExpand(b.data(), b.size(), eb, &lb));
	CHECK(ea.size() > s_text.size() + s_data.size());
	CHECKW(RpxRebuild(eb, lb, rb, why) && rb == b, why);
	std::vector<RpxSeg> lp;
	CHECK(RpxLayoutParse(RpxLayoutText(lb), lp) && RpxLayoutText(lp) == RpxLayoutText(lb));
	DeltaStats raw, exp;
	MakeDelta(MakeSignature(a.data(), a.size(), 2048), b.data(), b.size(), &raw);
	const Bytes de = MakeDelta(MakeSignature(ea.data(), ea.size(), 2048), eb.data(), eb.size(), &exp);
	Bytes et;
	CHECK(ApplyDelta(ea.data(), ea.size(), de.data(), de.size(), et, why) && et == eb);
	CHECK(RpxRebuild(et, lb, rb, why) && rb == b);
	CHECK(exp.literal * 4 < raw.literal);
	std::printf("delta: ok (a changed file: %llu literal bytes; the RPX: %llu literal over the file, %llu over its inflated sections)\n",
		(unsigned long long)st.literal, (unsigned long long)raw.literal, (unsigned long long)exp.literal);
}

static bool Update(Pc& h, Pc& g, bool bigSigs, fsys::path& out, UpdateSummary& sum, std::string& why)
{
	const Manifest mh = M(h), mg = M(g);
	State st;
	if (!MakeState(g.env, mg, "guest", bigSigs, st, why))
		return false;
	State st2;
	const Bytes enc = st.Encode();
	if (!State::Decode(enc, st2, why))
		return false;
	MakeOptions o;
	o.from = "Host";
	o.state = &st2;
	bool nothing = false;
	out = h.dir / "upd.s4mu";
	return MakeUpdate(h.env, mh, o, out, sum, nothing, why) && !nothing;
}

static void TestApply()
{
	Pc g = MakePc("a_guest"), h = MakePc("a_host");
	MakeHostNewer(h);
	h.env.packs[1].presets = "memory=4 GB";
	const Sha before = M(g).Digest();
	fsys::path upd;
	UpdateSummary sum;
	std::string why;
	CHECKW(Update(h, g, true, upd, sum, why), why);
	CHECK(sum.exe && sum.files == 3 && sum.removed == 1);
	CHECK(sum.payload < 200000);                      // the big file and the exe as deltas
	UpdateSummary rs;
	Manifest target;
	CHECK(ReadUpdateSummary(upd, rs, &target, why) && target.Digest() == M(h).Digest());
	// 0247: where it writes, as the room check's folders (the pack's short name; four folders deep at most; content/patch left out)
	CHECKW(sum.where == "Modpack: data/fighter/gyro (1), data/fighter/mario/script (1), data/sound (1), data/ui (1)", sum.where);
	CHECK(rs.where == sum.where);
	CHECKW(Stage(g.ws, g.env, upd, rs, why), why);
	CHECK(M(g).Digest() == before);                   // staging changes nothing
	CHECK(HavePending(g.ws));
	std::string rep;
	CHECKW(Commit(g.ws, g.Switcher(), rep), rep);
	g.env.packs[1].presets = "memory=4 GB";           // (the switcher set it in "Cemu's settings")
	CHECK(g.switches["Super Smash Bros. for Wii U/Mods/Extended Memory"].second == "memory=4 GB");
	CHECK(M(g).Digest() == M(h).Digest());
	CHECK(ReadFile(g.env.exePath) == ReadFile(h.env.exePath));
	CHECK(fsys::exists(g.env.packs[0].dir / "Thumbs.db"));   // junk left alone
	CHECK(HaveBackup(g.ws) && !HavePending(g.ws));
	// Undo, then Undo again (a redo)
	CHECKW(Undo(g.ws, g.Switcher(), rep), rep);
	g.env.packs[1].presets = "";
	CHECK(M(g).Digest() == before);
	CHECK(g.switches["Super Smash Bros. for Wii U/Mods/Extended Memory"].second == "");
	CHECKW(Undo(g.ws, g.Switcher(), rep), rep);
	g.env.packs[1].presets = "memory=4 GB";
	CHECK(M(g).Digest() == M(h).Digest());
	std::printf("apply: ok (%s; %s)\n", sum.Text().c_str(), rep.c_str());

	// an exe with no close base: refused, with what is needed, and nothing sent whole
	{
		Pc g2 = MakePc("a_guest2"), h2 = MakePc("a_host2");
		WriteFile(g2.env.exePath, MakeRpx(Code(300000, 99), Code(90000, 98), s_raw));
		fsys::path u2;
		UpdateSummary s2;
		CHECK(!Update(h2, g2, false, u2, s2, why));
		CHECKW(why.find("isn't close enough") != std::string::npos && why.find("need") != std::string::npos, why);
	}
	// an update made for other files: refused at Stage, nothing changed
	{
		Pc g3 = MakePc("a_guest3"), h3 = MakePc("a_host3");
		MakeHostNewer(h3);
		fsys::path u3;
		UpdateSummary s3;
		CHECKW(Update(h3, g3, true, u3, s3, why), why);
		WriteFile(g3.env.packs[0].dir / "content/patch/data/sound/big.nus3bank", Rand(3u << 20, 55));   // the guest's copy changed since
		const Sha b3 = M(g3).Digest();
		CHECK(!Stage(g3.ws, g3.env, u3, s3, why));
		CHECKW(why.find("isn't the one the update was made for") != std::string::npos, why);
		CHECK(M(g3).Digest() == b3 && !HavePending(g3.ws));
	}
	// an update for everyone with the old release (the tool's export --old-packs / --old-exe): the host's copy of its old release as the base
	{
		Pc g4 = MakePc("a_guest4"), old = MakePc("a_old"), h4 = MakePc("a_host4");
		MakeHostNewer(h4);
		Env oldEnv = h4.env;
		oldEnv.packsRoot = old.env.packsRoot;
		for (PackSource& p : oldEnv.packs)
			p.dir = oldEnv.packsRoot / p.folder;
		oldEnv.exePath = old.env.exePath;
		const Manifest oldM = M(old), mh = M(h4);
		MakeOptions o;
		o.from = "Host";
		o.oldEnv = &oldEnv;
		o.oldManifest = &oldM;
		UpdateSummary s4;
		bool nothing = false;
		const fsys::path u4 = h4.dir / "release.s4mu";
		CHECKW(MakeUpdate(h4.env, mh, o, u4, s4, nothing, why) && !nothing, why);
		CHECKW(Stage(g4.ws, g4.env, u4, s4, why), why);
		std::string rep;
		CHECKW(Commit(g4.ws, g4.Switcher(), rep), rep);
		CHECK(M(g4).Digest() == mh.Digest());
		std::printf("apply: an update for the old release ok (%s)\n", s4.Text().c_str());
	}
	std::printf("apply: refusals ok\n");
}

// a hand-made update (its header written here) with one bad path
static fsys::path BadUpdate(const fsys::path& at, const std::string& badPath)
{
	Manifest t;
	t.packs.resize(1);
	t.packs[0].name = "Super Smash Bros. for Wii U/Mods/Modpack";
	t.packs[0].folder = "Smash4Mods/Modpack";
	t.packs[0].content = true;
	const Bytes payload = { 'e', 'v', 'i', 'l' };
	const Sha s = Sha256(payload.data(), payload.size());
	FileEntry f;
	f.path = badPath;
	f.size = 4;
	f.sha = s;
	t.packs[0].files.push_back(f);
	std::string head = "s4modsync-update 1\nfrom Host\nsummary 1 0 4 0 0 4\nop put " + Esc(t.packs[0].name) + " " + Esc(badPath) +
		" 4 " + Hex(s) + " - - 0 4 -\n\nmanifest\n" + t.Text();
	Bytes b = { 'S', '4', 'M', 'U', 1, 0, 0, 0 };
	for (int i = 0; i < 8; i++)
		b.push_back((uint8_t)((uint64_t)head.size() >> (8 * i)));
	b.insert(b.end(), head.begin(), head.end());
	b.insert(b.end(), payload.begin(), payload.end());
	WriteFile(at, b);
	return at;
}
static void TestPathRefusals()
{
	Pc g = MakePc("p_guest");
	const Sha before = M(g).Digest();
	int i = 0;
	for (const char* bad : { "../../../evil.txt", "/tmp/evil.txt", "content\\..\\..\\evil.txt", "C:/evil.txt", "a/../../evil.txt" })
	{
		const fsys::path u = BadUpdate(g.dir / ("bad" + std::to_string(i++) + ".s4mu"), bad);
		UpdateSummary s;
		std::string why;
		CHECKW(!Stage(g.ws, g.env, u, s, why), bad);
		CHECKW(why.find("isn't safe") != std::string::npos, why);
	}
	CHECK(!fsys::exists(g.dir / "evil.txt") && !fsys::exists(s_tmp / "evil.txt") && !fsys::exists(g.env.packsRoot / "evil.txt"));
	CHECK(M(g).Digest() == before && !HavePending(g.ws));
	// a link inside the pack's folder leading out: refused when the update writes through it
	fsys::create_directories(g.dir / "outside");
	fsys::create_directory_symlink(g.dir / "outside", g.env.packs[0].dir / "content/patch/data/linked");
	const fsys::path u = BadUpdate(g.dir / "badlink.s4mu", "content/patch/data/linked/evil.txt");
	UpdateSummary s;
	std::string why;
	CHECK(!Stage(g.ws, g.env, u, s, why));
	CHECKW(why.find("link") != std::string::npos, why);
	CHECK(!fsys::exists(g.dir / "outside" / "evil.txt"));
	std::printf("path refusals: ok\n");
}

static void TestInterrupted()
{
	Pc g = MakePc("i_guest"), h = MakePc("i_host");
	MakeHostNewer(h);
	h.env.packs[1].presets = "memory=4 GB";           // a pack switch in the plan: the child dies there, every file moved by then
	const Sha before = M(g).Digest();
	const Bytes exeBefore = ReadFile(g.env.exePath);
	fsys::path upd;
	UpdateSummary sum;
	std::string why;
	CHECKW(Update(h, g, true, upd, sum, why), why);
	CHECKW(Stage(g.ws, g.env, upd, sum, why), why);
	// the apply in a child, killed at its pack switch (every file moved by then): the "PC stopped" mid-apply
	const pid_t pid = fork();
	if (pid == 0)
	{
		std::string r;
		Commit(g.ws, [](const PackSwitch& s, std::string&, bool& was, std::string&) { if (!s.query) _exit(7); was = true; return true; }, r);
		_exit(0);
	}
	int status = 0;
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
	CHECK(fsys::exists(g.ws.Journal()));
	CHECK(M(g).Digest() != before);                   // half applied
	std::string rep;
	CHECK(Recover(g.ws, g.Switcher(), rep));
	CHECK(M(g).Digest() == before);
	CHECK(ReadFile(g.env.exePath) == exeBefore);
	CHECK(!fsys::exists(g.ws.Journal()) && !HavePending(g.ws));
	std::printf("interrupted apply: ok (%s)\n", rep.c_str());
}

// ---- patch 0247: the user's guest ("the auto-updater puts the guest's smash 4 into infinite loading after finishing the install") ----
// Its history.log: "applied the update from Stabb (4157 files ..., 1 graphic pack switch, the exe CHANGES)" at 14:07:47, then at 14:07:59
// "an update's apply was interrupted ...: 3672 step(s) undone, every file put back as it was"; its next run's Cemu log: the host's new exe
// (RPX hash c8e75105). A second Cemu started while the restarted one was still applying read the live journal (3671 steps done) as an
// interrupted apply and rolled those steps back under it; the exe, the apply's last step, wasn't in what it read, so it stayed the new one:
// the new exe with the old files. Here: Cemu's settings as a file (the switcher writes it at once, as 0247's Cemu side does), a "Cemu"
// is a process.
struct FileSettings
{
	fsys::path file;
	std::map<std::string, std::pair<bool, std::string>> m;   // pack name: on, presets
	void Load()
	{
		m.clear();
		std::ifstream f(file);
		std::string l;
		while (std::getline(f, l))
		{
			const size_t a = l.find('\t'), b = l.find('\t', a + 1);
			if (a != std::string::npos && b != std::string::npos)
				m[l.substr(0, a)] = { l.substr(a + 1, b - a - 1) == "1", l.substr(b + 1) };
		}
	}
	void Save() const
	{
		std::string t;
		for (auto& [k, v] : m)
			t += k + "\t" + (v.first ? "1" : "0") + "\t" + v.second + "\n";
		WriteText(file, t);
	}
	PackSwitcher Sw()
	{
		return [this](const PackSwitch& s, std::string& oldPresets, bool& was, std::string&) {
			auto& e = m[s.name];
			was = e.first;
			oldPresets = e.second;
			if (s.query)
				return true;
			e = { s.enable, s.presets };
			Save();
			return true;
		};
	}
};
// the PC as Cemu would load it with these settings: each pack on or off, its presets
static Env EnvWith(const Pc& pc, const FileSettings& st)
{
	Env e = pc.env;
	std::vector<PackSource> all = pc.env.packs;
	for (const PackSource& s : pc.env.installed)
		if (std::none_of(all.begin(), all.end(), [&](const PackSource& x) { return x.name == s.name; }))
			all.push_back(s);
	e.packs.clear();
	e.installed.clear();
	for (PackSource s : all)
	{
		auto it = st.m.find(s.name);
		s.active = it == st.m.end() || it->second.first;
		s.presets = it == st.m.end() ? std::string() : it->second.second;
		e.installed.push_back(s);
		if (s.active)
			e.packs.push_back(s);
	}
	return e;
}
// a host and a guest laid out like the user's: the exe in the update's code/ (mlc01/usr/title/0005000e/10144f00/code/cross_f.rpx), the
// modpack a graphic pack laying its files over content/patch (Sm4shExplorer's loose files), the Extended Memory pack with a preset; the
// guest an older copy; `many` more new files so the apply has some length
struct Pair
{
	Pc g, h;
	FileSettings gs;
	Sha before{};
	Bytes exeBefore;
	fsys::path upd;
};
static Pair MakePair(const std::string& name, int many)
{
	Pair p;
	p.g = MakePc(name + "_guest");
	p.h = MakePc(name + "_host");
	MakeHostNewer(p.h);
	for (int i = 0; i < many; i++)
		WriteFile(p.h.env.packs[0].dir / ("content/patch/data/fighter/gyro/model/body/c" + std::to_string(i) + "/model.nud"), Rand(300, 5000 + i));
	p.h.env.packs[1].presets = "memory=4 GB";
	p.gs.file = p.g.dir / "settings.txt";
	p.gs.m[p.g.env.packs[0].name] = { true, "" };
	p.gs.m[p.g.env.packs[1].name] = { true, "" };
	p.gs.Save();
	p.before = M(p.g).Digest();
	p.exeBefore = ReadFile(p.g.env.exePath);
	UpdateSummary sum;
	std::string why;
	CHECKW(Update(p.h, p.g, true, p.upd, sum, why), why);
	CHECKW(Stage(p.g.ws, p.g.env, p.upd, sum, why), why);
	CHECK(fsys::exists(p.g.ws.Target()));
	return p;
}
static Sha DigestWith(const Pc& pc, const FileSettings& st)
{
	Manifest m;
	std::string why;
	CHECKW(BuildManifest(EnvWith(pc, st), m, why), why);
	return m.Digest();
}
static StartSteps Steps(FileSettings& st)
{
	StartSteps s;
	s.reloadSettings = [&st] { st.Load(); };
	s.saveSettings = [&st] { st.Save(); };
	s.undoWanted = [] { return false; };
	return s;
}
static bool WaitFile(const fsys::path& p, int secs)
{
	for (int i = 0; i < secs * 200; i++)
	{
		if (fsys::exists(p))
			return true;
		usleep(5000);
	}
	return false;
}
static int CountIn(const std::string& t, const std::string& w)
{
	int n = 0;
	for (size_t at = t.find(w); at != std::string::npos; at = t.find(w, at + 1))
		n++;
	return n;
}

static void TestSecondCemuDuringApply()
{
	Pair p = MakePair("race", 600);
	const fsys::path mid = p.g.dir / "mid", go = p.g.dir / "go";
	// Cemu A (the restarted one): its start's apply, held at half its steps until the second Cemu has had its go at the journal
	const pid_t pid = fork();
	if (pid == 0)
	{
		FileSettings st = p.gs;
		st.Load();
		TestHooks::afterStep = [&](size_t i, size_t n) {
			if (i == n / 2)
			{
				WriteText(mid, "mid");
				WaitFile(go, 60);
			}
		};
		const std::string r = StartApply(p.g.ws, st.Sw(), Steps(st));
		_exit(r.find("the update APPLIED") != std::string::npos ? 0 : 3);
	}
	CHECK(WaitFile(mid, 60));
	// the second Cemu (the user's 14:07:59 one): its start finds the journal of A's live apply
	CHECK(fsys::exists(p.g.ws.Journal()) && ApplyBusy(p.g.ws));
	std::string rep;
	CHECK(!Recover(p.g.ws, p.g.Switcher(), rep));     // never rolled back under A
	CHECKW(rep.find("left alone") != std::string::npos, rep);
	CHECK(fsys::exists(p.g.ws.Journal()) && HavePending(p.g.ws));
	UpdateSummary s2;
	std::string why;
	CHECK(!Stage(p.g.ws, p.g.env, p.upd, s2, why));  // (nor a new stage over A's source files)
	CHECKW(why.find("another Cemu") != std::string::npos, why);
	// ... nor its start's apply: it waits for A, then reads the settings A wrote
	FileSettings b = p.gs;
	b.Load();                                          // (read before A's switch: what the user's second Cemu had)
	CHECK(b.m[p.g.env.packs[1].name].second.empty());
	std::string bRep;
	std::thread bt([&] { bRep = StartApply(p.g.ws, b.Sw(), Steps(b)); });
	usleep(300000);
	WriteText(go, "go");
	bt.join();
	int status = 0;
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECKW(bRep.find("waited for another Cemu") != std::string::npos && bRep.find("interrupted") == std::string::npos, bRep);
	CHECK(b.m[p.g.env.packs[1].name] == std::make_pair(true, std::string("memory=4 GB")));   // A's switch, read again after the wait
	b.Save();                                          // the second Cemu's own settings save (its exit): the switch stays
	FileSettings disk = p.gs;
	disk.Load();
	CHECK(disk.m[p.g.env.packs[1].name].second == "memory=4 GB");
	// the guest is the host's: files, exe, packs; one "applied" line, no "interrupted"
	CHECK(DigestWith(p.g, disk) == M(p.h).Digest());
	CHECK(ReadFile(p.g.env.exePath) == ReadFile(p.h.env.exePath));
	const std::string hist = ReadText(p.g.ws.History());
	CHECKW(CountIn(hist, "applied the update") == 1 && CountIn(hist, "interrupted") == 0, hist);
	CHECK(!fsys::exists(p.g.ws.Journal()) && !HavePending(p.g.ws) && HaveBackup(p.g.ws));
	VerifyTarget t;
	CHECK(PendingVerify(p.g.ws, t));
	const VerifyResult vr = VerifyState(EnvWith(p.g, disk), t);
	CHECKW(vr.ok, vr.Text());
	std::printf("second Cemu during an apply: ok (the journal left alone, its start waited: %s)\n", bRep.c_str());
}

// the old code's outcome (rebuilt by hand: the files put back, the exe left new): the check after the apply holds the game
static void TestVerifyCatchesMismatch()
{
	Pair p = MakePair("verify", 20);
	std::string rep;
	FileSettings st = p.gs;
	st.Load();
	rep = StartApply(p.g.ws, st.Sw(), Steps(st));
	CHECKW(rep.find("APPLIED") != std::string::npos, rep);
	VerifyTarget t;
	CHECK(PendingVerify(p.g.ws, t));
	CHECK(t.m.Digest() == M(p.h).Digest() && t.exe == p.g.env.exePath && t.titleId == 0x0005000010144F00ull);
	CHECKW(VerifyState(EnvWith(p.g, st), t).ok, VerifyState(EnvWith(p.g, st), t).Text());
	// (1) the Extended Memory pack off (the settings saved over by another Cemu): only the packs differ, the switches that fix it
	{
		FileSettings off = st;
		off.m[p.g.env.packs[1].name] = { false, "" };
		const VerifyResult r = VerifyState(EnvWith(p.g, off), t);
		CHECK(!r.ok && r.packsOnly);
		CHECKW(r.Text().find("Extended Memory is off here") != std::string::npos, r.Text());
		std::vector<PackSwitch> sw;
		std::string why;
		CHECKW(SwitchesFor(EnvWith(p.g, off), t.m, sw, why), why);
		CHECK(sw.size() == 1 && sw[0].enable && sw[0].presets == "memory=4 GB" && sw[0].configKey == p.g.env.packs[1].configKey);
		std::string o;
		bool was = false;
		off.Sw()(sw[0], o, was, why);
		CHECK(VerifyState(EnvWith(p.g, off), t).ok);
		// its preset wrong
		off.m[p.g.env.packs[1].name] = { true, "memory=2 GB" };
		const VerifyResult r2 = VerifyState(EnvWith(p.g, off), t);
		CHECKW(!r2.ok && r2.packsOnly && r2.Text().find("presets") != std::string::npos, r2.Text());
	}
	// (2) the user's guest: the files put back, the exe left the host's
	{
		const Bytes newExe = ReadFile(p.g.env.exePath);
		CHECKW(Undo(p.g.ws, st.Sw(), rep), rep);
		CHECK(M(p.g).Digest() == p.before);
		WriteFile(p.g.env.exePath, newExe);
		const VerifyResult r = VerifyState(EnvWith(p.g, st), t);
		CHECK(!r.ok && !r.packsOnly);
		CHECKW(r.Text().find("Modpack's files") != std::string::npos, r.Text());
		WriteFile(p.g.env.exePath, p.exeBefore);
		CHECKW(Undo(p.g.ws, st.Sw(), rep), rep);      // (redo)
		CHECK(VerifyState(EnvWith(p.g, st), t).ok);
	}
	// (3) the exe not the host's (the files are)
	{
		WriteFile(p.g.env.exePath, p.exeBefore);
		const VerifyResult r = VerifyState(EnvWith(p.g, st), t);
		CHECKW(!r.ok && !r.packsOnly && r.Text().find("the exe is") != std::string::npos, r.Text());
	}
	// (4) a pack on here that the host hasn't
	{
		FileSettings x = st;
		Pc g2 = p.g;
		PackSource extra;
		extra.name = "Super Smash Bros. for Wii U/Mods/isolatedTest";
		extra.folder = "Smash4Mods/isolatedTest";
		extra.dir = g2.env.packsRoot / extra.folder;
		extra.content = true;
		WriteFile(extra.dir / "content/patch/data/x.bin", Rand(10, 1));
		g2.env.installed.push_back(extra);
		x.m[extra.name] = { true, "" };
		WriteFile(g2.env.exePath, ReadFile(p.h.env.exePath));
		const VerifyResult r = VerifyState(EnvWith(g2, x), t);
		CHECKW(!r.ok && r.packsOnly && r.Text().find("isolatedTest is on here") != std::string::npos, r.Text());
		std::vector<PackSwitch> sw;
		std::string why;
		CHECK(SwitchesFor(EnvWith(g2, x), t.m, sw, why) && sw.size() == 1 && !sw[0].enable && sw[0].name == extra.name);
	}
	std::printf("the check after the apply: ok (a pack off, a preset, the old files with the new exe, the exe, an extra pack)\n");
}

// a Cemu killed in its apply (a crash, a power cut) at each kind of moment: the next start's Recover puts back every file, the exe and
// the switches; killed after the commit line, it finishes the apply instead
static void TestKilledApply()
{
	enum When { HALF, AFTER_EXE, AFTER_SWITCH, AFTER_COMMIT };
	for (When w : { HALF, AFTER_EXE, AFTER_SWITCH, AFTER_COMMIT })
	{
		Pair p = MakePair("kill" + std::to_string((int)w), 60);
		const pid_t pid = fork();
		if (pid == 0)
		{
			FileSettings st = p.gs;
			st.Load();
			TestHooks::afterStep = [w](size_t i, size_t n) {
				if ((w == HALF && i == n / 2) || (w == AFTER_EXE && i + 1 == n))
					_exit(7);
			};
			TestHooks::afterCommitLine = [w] {
				if (w == AFTER_COMMIT)
					_exit(7);
			};
			PackSwitcher sw = st.Sw();
			PackSwitcher dying = [&](const PackSwitch& s, std::string& o, bool& was, std::string& why) {
				sw(s, o, was, why);                   // (in the settings file)
				if (w == AFTER_SWITCH && !s.query)
					_exit(7);                         // (before the journal's "switched" line)
				return true;
			};
			StartApply(p.g.ws, dying, Steps(st));
			_exit(0);
		}
		int status = 0;
		waitpid(pid, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
		CHECK(fsys::exists(p.g.ws.Journal()));
		FileSettings st = p.gs;
		st.Load();
		if (w == AFTER_SWITCH)
			CHECK(st.m[p.g.env.packs[1].name].second == "memory=4 GB");   // (the switch was in the file)
		const std::string r = StartApply(p.g.ws, st.Sw(), Steps(st));
		FileSettings disk = p.gs;
		disk.Load();
		const std::string hist = ReadText(p.g.ws.History());
		if (w == AFTER_COMMIT)
		{
			CHECKW(r.find("had finished") != std::string::npos, r);
			CHECK(DigestWith(p.g, disk) == M(p.h).Digest());
			CHECK(ReadFile(p.g.env.exePath) == ReadFile(p.h.env.exePath));
			CHECK(HaveBackup(p.g.ws) && !HavePending(p.g.ws) && !fsys::exists(p.g.ws.Stage()));
			VerifyTarget t;
			CHECK(PendingVerify(p.g.ws, t) && VerifyState(EnvWith(p.g, disk), t).ok);
			std::string rep;
			CHECKW(Undo(p.g.ws, disk.Sw(), rep), rep);   // its backup works
			CHECK(M(p.g).Digest() == p.before && ReadFile(p.g.env.exePath) == p.exeBefore);
		}
		else
		{
			CHECKW(r.find("interrupted") != std::string::npos && r.find("every file put back") != std::string::npos, r);
			CHECKW(w == HALF ? r.find("the exe untouched") != std::string::npos : r.find("the exe put back") != std::string::npos, r);
			CHECK(M(p.g).Digest() == p.before);
			CHECK(ReadFile(p.g.env.exePath) == p.exeBefore);
			CHECK(disk.m[p.g.env.packs[1].name] == std::make_pair(true, std::string()));   // the switch put back in the file
			CHECK(DigestWith(p.g, disk) == p.before);
			CHECK(!HavePending(p.g.ws) && !fsys::exists(p.g.ws.Target()));
			VerifyTarget t;
			CHECK(!PendingVerify(p.g.ws, t));
		}
		CHECK(!fsys::exists(p.g.ws.Journal()));
		// a start after that does nothing more
		CHECK(StartApply(p.g.ws, st.Sw(), Steps(st)).empty());
		std::printf("killed apply (%s): ok (%s)\n", w == HALF ? "at half its steps" : w == AFTER_EXE ? "after the exe" : w == AFTER_SWITCH ?
			"at its pack switch" : "after its commit line", r.c_str());
	}
}

// the lock itself: taken once per process (re-entered by its own thread, not another), let go at a process's end even when it's killed
static void TestApplyLock()
{
	Workspace ws;
	ws.dir = s_tmp / "lock_ws";
	fsys::create_directories(ws.dir);
	{
		ApplyLock a(ws);
		CHECK(a.Try());
		ApplyLock b(ws);
		CHECK(b.Try());                                // (the same thread: re-entered)
		bool other = true;
		std::thread([&] { ApplyLock c(ws); other = c.Try(); }).join();
		CHECK(!other);                                 // another thread of this process: not
		CHECK(!ApplyBusy(ws));                         // (no other process)
	}
	const pid_t pid = fork();
	if (pid == 0)
	{
		ApplyLock l(ws);
		if (!l.Try())
			_exit(3);
		WriteText(ws.dir / "held", "1");
		pause();                                       // (killed while holding it)
		_exit(0);
	}
	CHECK(WaitFile(ws.dir / "held", 30));
	CHECK(ApplyBusy(ws));
	{
		ApplyLock l(ws);
		CHECK(!l.Try() && !l.Wait(300));
	}
	kill(pid, SIGKILL);
	waitpid(pid, nullptr, 0);
	CHECK(!ApplyBusy(ws));
	ApplyLock l(ws);
	CHECK(l.Wait(2000));
	std::printf("apply lock: ok\n");
}

// 0247: the update's "where": the guest's 51 missing Edit files named as the room check's refusal named their folders
static void TestWhere()
{
	CHECK(PartOf("content/patch/data/stage/end/RulesTest/model/x.nud") == "data/stage/end/RulesTest");
	CHECK(PartOf("content/patch/data/model/enemy/bubble/c00/model.nud") == "data/model/enemy/bubble");
	CHECK(PartOf("content/patch/data/sound/a.bin") == "data/sound" && PartOf("rules.txt") == "(top)" && PartOf("Content\\Patch\\data\\x.bin") == "data");
	std::vector<std::pair<std::string, std::string>> f;
	const char* parts[] = { "data/model/enemy/bubble", "data/stage/end/RulesTest", "data/stage/end/SR_Field", "data/stage/melee/RulesTest",
		"data/stage/melee/SR_Field" };
	const int counts[] = { 3, 12, 14, 10, 12 };
	for (int i = 0; i < 5; i++)
		for (int k = 0; k < counts[i]; k++)
			f.emplace_back("Super Smash Bros. for Wii U/Mods/Edit", std::string("content/patch/") + parts[i] + "/f" + std::to_string(k) + ".bin");
	CHECKW(WhereText(f) == "Edit: data/stage/end/SR_Field (14), data/stage/end/RulesTest (12), data/stage/melee/SR_Field (12), "
		"data/stage/melee/RulesTest (10), data/model/enemy/bubble (3)", WhereText(f));
	CHECKW(WhereText(f, 2) == "Edit: data/stage/end/SR_Field (14), data/stage/end/RulesTest (12); and 3 more folders", WhereText(f, 2));
	f.emplace_back("Super Smash Bros. for Wii U/Mods/Extended Memory", "rules.txt");
	CHECK(WhereText(f).find("; Extended Memory: (top) (1)") != std::string::npos && WhereText({}).empty());
	printf("the update's where: ok\n");
}

// ---- the transfer ----
// an in-memory wire pair: each datagram dropped with probability `loss`, the rest delivered in a shuffled order
struct MemNet
{
	std::mutex mu;
	std::deque<Bytes> q[2];
	double loss = 0;
	std::mt19937 rng{ 5 };
	uint64_t sent = 0, dropped = 0;
	size_t peak = 0;                                  // 0248: the most datagrams queued one way (the burst an uncapped pull makes)
};
struct MemWire : Wire
{
	std::shared_ptr<MemNet> n;
	int side;
	MemWire(std::shared_ptr<MemNet> n_, int s) : n(std::move(n_)), side(s) {}
	bool Send(const uint8_t* d, size_t len) override
	{
		std::unique_lock _l(n->mu);
		n->sent++;
		if (std::uniform_real_distribution<double>(0, 1)(n->rng) < n->loss)
		{
			n->dropped++;
			return true;
		}
		auto& q = n->q[1 - side];
		q.emplace_back(d, d + len);
		n->peak = (std::max)(n->peak, q.size());
		if (q.size() > 2 && n->rng() % 4 == 0)
			std::swap(q.back(), q[q.size() - 2]);
		return true;
	}
	bool Recv(Bytes& out) override
	{
		std::unique_lock _l(n->mu);
		if (n->q[side].empty())
			return false;
		out = std::move(n->q[side].front());
		n->q[side].pop_front();
		return true;
	}
};
static Endpoint::Options HostOpts(Pc& h, std::vector<std::string>* log)
{
	Endpoint::Options o;
	o.role = PeerRole::Host;
	o.ws = h.ws;
	o.name = "Host";   // (0248: no rate cap, as Cemu's default)
	o.log = [log](const std::string& t) { if (log) log->push_back("[host] " + t); };
	o.makeUpdate = [&h](const State& st, const fsys::path& out, UpdateSummary& sum, bool& nothing, std::string& why) {
		const Manifest mh = M(h);
		MakeOptions mo;
		mo.from = "Host";
		mo.state = &st;
		return MakeUpdate(h.env, mh, mo, out, sum, nothing, why);
	};
	return o;
}
static Endpoint::Options GuestOpts(Pc& g, std::vector<std::string>* log)
{
	Endpoint::Options o;
	o.role = PeerRole::Guest;
	o.ws = g.ws;
	o.name = "Guest";
	o.log = [log](const std::string& t) { if (log) log->push_back("[guest] " + t); };
	o.makeState = [&g](State& st, std::string& why) { return MakeState(g.env, M(g), "Guest", true, st, why); };
	o.stage = [&g](const fsys::path& u, UpdateSummary& s, std::string& why) { return Stage(g.ws, g.env, u, s, why); };
	return o;
}
static bool RunUntil(const std::function<bool()>& done, const std::function<void(uint64_t)>& tick, int secs)
{
	const uint64_t t0 = NowMs();
	while (!done())
	{
		if (NowMs() - t0 > (uint64_t)secs * 1000)
			return false;
		tick(NowMs());
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return true;
}
static void TestTransfer()
{
	Pc g = MakePc("t_guest"), h = MakePc("t_host");
	MakeHostNewer(h);
	// a bigger change so the transfer has some length: a new 2 MiB file
	WriteFile(h.env.packs[0].dir / "content/patch/data/stage/new_stage.bin", Rand(2u << 20, 77));
	auto net = std::make_shared<MemNet>();
	net->loss = 0.15;
	std::vector<std::string> log;
	Endpoint host(std::make_shared<MemWire>(net, 0), HostOpts(h, &log));
	Endpoint guest(std::make_shared<MemWire>(net, 1), GuestOpts(g, &log));
	auto tick = [&](uint64_t now) {
		host.Tick(now);
		guest.Tick(now);
	};
	guest.Ask();
	CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::Offered; }, tick, 30));
	const OfferView v = guest.View();
	CHECK(v.from == "Host" && v.summary.exe && v.summary.files == 4);
	CHECKW(v.summary.where.find("Modpack: ") == 0 && v.summary.where.find("data/stage (1)") != std::string::npos, v.summary.where);   // 0247: on the wire
	// a match on the host: the download holds
	host.SetPaused(true);
	guest.Accept(true);
	CHECK(RunUntil([&] { return guest.View().paused; }, tick, 10));   // (the host's "busy" answer can be lost too: asked again)
	RunUntil([] { return false; }, tick, 1);
	CHECK(guest.View().have == 0 && guest.View().paused);
	host.SetPaused(false);
	CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::Staged || guest.View().stage == OfferView::Stage::Failed; }, tick, 60));
	CHECKW(guest.View().stage == OfferView::Stage::Staged, guest.View().text);
	std::string rep;
	CHECKW(Commit(g.ws, g.Switcher(), rep), rep);
	CHECK(M(g).Digest() == M(h).Digest());
	std::printf("transfer: ok (15%% lost: %llu of %llu datagrams; guest %s)\n", (unsigned long long)net->dropped, (unsigned long long)net->sent,
		guest.StatsText().c_str());
	if (s_fail)
		for (auto& l : log)
			std::printf("  %s\n", l.c_str());
}

// 0248: the pull with no rate cap (Cemu's default now) and with CEMU_SMASH4_MODSYNC_RATE's cap: the download's speed on this machine, each
// endpoint ticked every tickMs as Cemu's sync thread is (5 ms while a transfer runs)
static double SpeedRun(const char* tag, uint64_t cap, uint32_t tickMs, double loss, uint32_t mib, uint64_t* peakInflightOut = nullptr)
{
	Pc g = MakePc(std::string("s_guest_") + tag), h = MakePc(std::string("s_host_") + tag);
	MakeHostNewer(h);
	WriteFile(h.env.packs[0].dir / "content/patch/data/stage/big_stage.bin", Rand((size_t)mib << 20, 91));
	auto net = std::make_shared<MemNet>();
	net->loss = loss;
	Endpoint::Options ho = HostOpts(h, nullptr), go = GuestOpts(g, nullptr);
	ho.maxBytesPerSec = go.maxBytesPerSec = cap;
	Endpoint host(std::make_shared<MemWire>(net, 0), ho);
	Endpoint guest(std::make_shared<MemWire>(net, 1), go);
	auto tick = [&](uint64_t now) {
		host.Tick(now);
		guest.Tick(now);
	};
	auto run = [&](const std::function<bool()>& done, int secs) {
		const uint64_t t0 = NowMs();
		while (!done())
		{
			if (NowMs() - t0 > (uint64_t)secs * 1000)
				return false;
			tick(NowMs());
			std::this_thread::sleep_for(std::chrono::milliseconds(tickMs));
		}
		return true;
	};
	guest.Ask();
	CHECK(run([&] { return guest.View().stage == OfferView::Stage::Offered; }, 60));
	guest.Accept(true);
	CHECK(run([&] { return guest.View().stage == OfferView::Stage::Downloading; }, 30));
	const uint64_t t0 = NowMs();
	const uint64_t size = guest.View().size;
	CHECK(run([&] { const OfferView v = guest.View(); return v.stage != OfferView::Stage::Downloading || v.have >= v.size; }, 120));
	const double secs = (std::max)(0.001, (double)(NowMs() - t0) / 1000.0);
	CHECK(run([&] { return guest.View().stage == OfferView::Stage::Staged || guest.View().stage == OfferView::Stage::Failed; }, 120));
	CHECKW(guest.View().stage == OfferView::Stage::Staged, guest.View().text);
	std::string rep;
	CHECKW(Commit(g.ws, g.Switcher(), rep), rep);
	CHECK(M(g).Digest() == M(h).Digest());
	const double mibs = (double)size / (1024.0 * 1024.0) / secs;
	const size_t peakQueue = net->peak;
	std::printf("speed (%s): %.1f MiB in %.2f s = %.1f MiB/s (cap %s, tick %u ms, %.0f%% lost; the most datagrams queued one way %zu)\n",
		tag, (double)size / (1024.0 * 1024.0), secs, mibs, cap ? (std::to_string(cap / 1024) + " KiB/s").c_str() : "none", tickMs, loss * 100,
		peakQueue);
	if (peakInflightOut)
		*peakInflightOut = peakQueue;
	return mibs;
}
static void TestSpeed()
{
	uint64_t peak = 0;
	const double free5 = SpeedRun("nocap_5ms", 0, 5, 0.0, 24, &peak);
	CHECKW(peak <= 512 + 16, std::to_string(peak));         // the window's ceiling (512 chunks in flight) bounds the burst on the wire
	SpeedRun("nocap_1ms", 0, 1, 0.0, 24);
	SpeedRun("nocap_5ms_lossy", 0, 5, 0.15, 8);
	const double capped = SpeedRun("cap_1MiB", 1024 * 1024, 5, 0.0, 4);
	CHECKW(capped < 1.3, std::to_string(capped));            // CEMU_SMASH4_MODSYNC_RATE still caps it
	CHECKW(free5 > capped * 4, std::to_string(free5));       // and without it the pull is far faster
}

static void TestResume()
{
	Pc g = MakePc("r_guest"), h = MakePc("r_host");
	MakeHostNewer(h);
	WriteFile(h.env.packs[0].dir / "content/patch/data/stage/new_stage.bin", Rand(3u << 20, 78));
	auto net = std::make_shared<MemNet>();
	net->loss = 0.05;
	std::vector<std::string> log;
	uint64_t firstChunks = 0;
	Sha updId{};
	{
		Endpoint host(std::make_shared<MemWire>(net, 0), HostOpts(h, &log));
		auto guest = std::make_unique<Endpoint>(std::make_shared<MemWire>(net, 1), GuestOpts(g, &log));
		guest->TestStopAfter(1500);                   // ~1.5 MB of ~3 MB, then the "connection drops"
		auto tick = [&](uint64_t now) {
			host.Tick(now);
			guest->Tick(now);
		};
		guest->Ask();
		CHECK(RunUntil([&] { return guest->View().stage == OfferView::Stage::Offered; }, tick, 30));
		updId = guest->View().updateId;
		guest->Accept(true);
		RunUntil([&] { return guest->View().have >= 1400 * CHUNK; }, tick, 30);
		RunUntil([] { return false; }, tick, 1);
		firstChunks = guest->View().have / CHUNK;
		CHECK(guest->View().stage == OfferView::Stage::Downloading);
		guest.reset();                                // the guest's Cemu closes: its part file and bitmap stay
	}
	{
		std::lock_guard _l(net->mu);
		net->q[0].clear();
		net->q[1].clear();
	}
	// a new run: new endpoints (the host's too), the same files: the same state, the same update, taken up again without asking
	Endpoint host(std::make_shared<MemWire>(net, 0), HostOpts(h, &log));
	Endpoint guest(std::make_shared<MemWire>(net, 1), GuestOpts(g, &log));
	auto tick = [&](uint64_t now) {
		host.Tick(now);
		guest.Tick(now);
	};
	guest.Ask();
	CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::Downloading || guest.View().stage == OfferView::Stage::Offered; },
		tick, 30));
	CHECK(guest.View().stage == OfferView::Stage::Downloading);   // accepted before: not asked again
	CHECK(guest.View().updateId == updId);
	CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::Staged || guest.View().stage == OfferView::Stage::Failed; }, tick, 60));
	CHECKW(guest.View().stage == OfferView::Stage::Staged, guest.View().text);
	bool resumed = false;
	for (auto& l : log)
		resumed = resumed || (l.find("resuming") != std::string::npos && l.find(".s4mu") != std::string::npos);
	CHECK(resumed);
	const std::string st = guest.StatsText();
	const uint64_t second = std::stoull(st.substr(st.find("asked ") + 6));
	std::string rep;
	CHECKW(Commit(g.ws, g.Switcher(), rep), rep);
	CHECK(M(g).Digest() == M(h).Digest());
	std::printf("resume: ok (%llu chunks before the cut, %llu asked after it; %s)\n", (unsigned long long)firstChunks, (unsigned long long)second,
		st.c_str());
	if (s_fail)
		for (auto& l : log)
			std::printf("  %s\n", l.c_str());
}

// ---- the two-process room offer ----
struct UdpWire : Wire
{
	int fd = -1;
	sockaddr_in peer{};
	UdpWire(uint16_t localPort, uint16_t peerPort)
	{
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(localPort);
		bind(fd, (sockaddr*)&a, sizeof(a));
		fcntl(fd, F_SETFL, O_NONBLOCK);
		peer = a;
		peer.sin_port = htons(peerPort);
	}
	~UdpWire() override { close(fd); }
	bool Send(const uint8_t* d, size_t n) override { return sendto(fd, d, n, 0, (sockaddr*)&peer, sizeof(peer)) == (ssize_t)n; }
	bool Recv(Bytes& out) override
	{
		uint8_t buf[2048];
		const ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n <= 0)
			return false;
		out.assign(buf, buf + n);
		return true;
	}
	int Fd() const { return fd; }
};
#ifdef MODSYNC_WITH_MUX
// the room connection's pipe (a UDP socket here instead of iroh) and Mux, with the sync on its own channel as Cemu has it
struct UdpPipe : Smash4Net::Pipe
{
	UdpWire u;
	UdpPipe(uint16_t a, uint16_t b) : u(a, b) {}
	int Send(const uint8_t* d, size_t n) override { return u.Send(d, n) ? 0 : -1; }
	int Recv(uint8_t* buf, size_t cap) override
	{
		Bytes b;
		if (!u.Recv(b))
			return 0;
		if (b.size() > cap)
			return -1;
		memcpy(buf, b.data(), b.size());
		return (int)b.size();
	}
	bool Connected() override { return true; }
};
struct MuxWire : Wire
{
	std::shared_ptr<Smash4Net::Mux> mux;
	explicit MuxWire(std::shared_ptr<Smash4Net::Mux> m) : mux(std::move(m)) { mux->Attach(Smash4Net::Mux::CH_SYNC, true); }
	bool Send(const uint8_t* d, size_t n) override { return mux->Send(Smash4Net::Mux::CH_SYNC, d, n); }
	bool Recv(Bytes& out) override { return mux->Recv(Smash4Net::Mux::CH_SYNC, out); }
};
#endif
static std::shared_ptr<Wire> RoomWire(uint16_t a, uint16_t b, const char** how)
{
#ifdef MODSYNC_WITH_MUX
	*how = "the room's Mux, channel CH_SYNC, over UDP";
	auto mux = std::make_shared<Smash4Net::Mux>(std::make_shared<UdpPipe>(a, b));
	return std::make_shared<MuxWire>(mux);
#else
	*how = "a plain UDP wire";
	return std::make_shared<UdpWire>(a, b);
#endif
}
static int TwoProcess()
{
	Pc g = MakePc("x_guest"), h = MakePc("x_host");
	MakeHostNewer(h);
	WriteFile(h.env.packs[0].dir / "content/patch/data/stage/new_stage.bin", Rand(2u << 20, 79));
	const uint16_t hp = (uint16_t)(42000 + getpid() % 1000), gp = (uint16_t)(hp + 1000);
	const pid_t pid = fork();
	if (pid == 0)
	{
		// the host's process: serves until killed
		const char* how;
		Endpoint host(RoomWire(hp, gp, &how), HostOpts(h, nullptr));
		while (true)
		{
			host.Tick(NowMs());
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}
	const char* how = "";
	std::vector<std::string> log;
	Endpoint guest(RoomWire(gp, hp, &how), GuestOpts(g, &log));
	auto tick = [&](uint64_t now) { guest.Tick(now); };
	guest.Ask();
	const bool offered = RunUntil([&] { return guest.View().stage == OfferView::Stage::Offered; }, tick, 30);
	CHECK(offered);
	if (offered)
	{
		const OfferView v = guest.View();
		CHECK(v.from == "Host" && v.summary.exe);
		guest.Accept(true);
		CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::Staged || guest.View().stage == OfferView::Stage::Failed; }, tick, 60));
		CHECKW(guest.View().stage == OfferView::Stage::Staged, guest.View().text);
		std::string rep;
		CHECKW(Commit(g.ws, g.Switcher(), rep), rep);
		CHECK(M(g).Digest() == M(h).Digest());
		// the room checks again: the guest's state now matches; the host says there is nothing to send
		guest.Ask();
		CHECK(RunUntil([&] { return guest.View().stage == OfferView::Stage::NothingToDo; }, tick, 30));
	}
	kill(pid, SIGKILL);
	waitpid(pid, nullptr, 0);
	std::printf("two processes: %s (%s; %s)\n", s_fail ? "FAILED" : "ok", how, guest.StatsText().c_str());
	if (s_fail)
		for (auto& l : log)
			std::printf("  %s\n", l.c_str());
	return s_fail;
}

// ---- 0249: the automatic restart's decision and the boot marker ----
static void TestAutoRestart()
{
	using S = AutoRestart::State;
	AutoRestart::Options o;
	o.countdownMs = 5000;
	o.settleMs = 3000;
	{
		// staged between matches: settle, then 5 s, then Fire once, then Fired
		AutoRestart a(o);
		CHECK(a.Tick(1000, false, "", false) == S::Idle);
		CHECK(a.Tick(2000, true, "u1", false) == S::Settle);
		CHECK(a.Tick(4999, true, "u1", false) == S::Settle);
		CHECK(a.Tick(5000, true, "u1", false) == S::Countdown && a.RemainingMs() == 5000);
		CHECK(a.Tick(7500, true, "u1", false) == S::Countdown && a.RemainingMs() == 2500);
		CHECK(a.Tick(10000, true, "u1", false) == S::Fire);
		CHECK(a.Tick(10050, true, "u1", false) == S::Fired);
		CHECK(a.Tick(20000, true, "u1", false) == S::Fired);
		CHECK(!a.Cancel());
	}
	{
		// staged during a match: nothing until it ends, then settle (back in the menus), countdown; a match starting in the countdown
		// stops it, and it starts over after that match; never Fire while a match runs
		AutoRestart a(o);
		CHECK(a.Tick(0, true, "u1", true) == S::WaitMatch);
		for (uint64_t t = 0; t < 600000; t += 1000)
			CHECK(a.Tick(t, true, "u1", true) == S::WaitMatch);
		CHECK(a.Tick(600000, true, "u1", false) == S::Settle);
		CHECK(a.Tick(601000, true, "u1", true) == S::WaitMatch);    // (a rematch before the settle ends)
		CHECK(a.Tick(700000, true, "u1", false) == S::Settle);
		CHECK(a.Tick(703000, true, "u1", false) == S::Countdown);
		CHECK(a.Tick(707000, true, "u1", true) == S::WaitMatch);    // a match in the countdown: stopped
		CHECK(a.Tick(800000, true, "u1", false) == S::Settle);
		CHECK(a.Tick(803000, true, "u1", false) == S::Countdown && a.RemainingMs() == 5000);
		CHECK(a.Tick(808000, true, "u1", false) == S::Fire);
	}
	{
		// Cancel: no restart for that update (it stays staged; the window's button is the way); a new update starts over
		AutoRestart a(o);
		a.Tick(0, true, "u1", false);
		a.Tick(3000, true, "u1", false);
		CHECK(a.Now() == S::Countdown);
		CHECK(a.Cancel());
		for (uint64_t t = 3000; t < 100000; t += 500)
			CHECK(a.Tick(t, true, "u1", t % 2000 == 0) == S::Cancelled);
		CHECK(a.Tick(100000, true, "u2", false) == S::Settle);       // another update from the host
		CHECK(a.Cancel() && a.Now() == S::Cancelled);                // (cancelled while settling too)
		CHECK(a.Tick(200000, false, "", false) == S::Idle);          // applied / undone elsewhere: nothing staged
		CHECK(a.Tick(200001, true, "u2", false) == S::Settle);       // (staged again: offered again)
		AutoRestart w(o);
		w.Tick(0, true, "u1", true);
		CHECK(w.Cancel() && w.Tick(10, true, "u1", false) == S::Cancelled);   // cancelled while waiting for the match
	}
	std::printf("automatic restart: ok\n");
}
// patch 0260: no wait by default; CEMU_SMASH4_MODSYNC_RESTART_DELAY's countdown; CEMU_SMASH4_MODSYNC_RESTART=ask
static void TestAutoRestart0260()
{
	using S = AutoRestart::State;
	{
		// the default: no settle, no countdown
		const AutoRestart::Options d;
		CHECK(d.countdownMs == 0 && d.settleMs == 0);
	}
	{
		// staged with no match on this PC: Fire on that very Tick, once
		AutoRestart a;
		CHECK(a.Tick(1000, false, "", false) == S::Idle);
		CHECK(a.Tick(2000, true, "u1", false) == S::Fire && a.RemainingMs() == 0);
		CHECK(a.Tick(2005, true, "u1", false) == S::Fired);
		CHECK(a.Tick(9000, true, "u1", false) == S::Fired);
		CHECK(!a.Cancel());
	}
	{
		// staged mid-match: held through a 10-minute match (the busy flag every 5 ms pass), Fire on the first Tick after it ends; never during
		AutoRestart a;
		CHECK(a.Tick(0, true, "u1", true) == S::WaitMatch);
		int fires = 0;
		for (uint64_t t = 5; t < 600000; t += 5)
			fires += a.Tick(t, true, "u1", true) == S::Fire;
		CHECK(fires == 0 && a.Now() == S::WaitMatch);
		CHECK(a.Tick(600000, true, "u1", false) == S::Fire);
		CHECK(a.Tick(600005, true, "u1", true) == S::Fired);           // (a new match after it: nothing more)
	}
	{
		// staged while nothing is staged yet and a match runs, then the update changes mid-match: still held, Fire at the end
		AutoRestart a;
		a.Tick(0, true, "u1", true);
		CHECK(a.Tick(100, true, "u2", true) == S::WaitMatch);
		CHECK(a.Tick(200, true, "u2", false) == S::Fire);
	}
	{
		// Cancel while waiting for the match: nothing at its end; a new update from the host: at once again
		AutoRestart a;
		a.Tick(0, true, "u1", true);
		CHECK(a.Cancel() && a.Now() == S::Cancelled);
		CHECK(a.Tick(10, true, "u1", false) == S::Cancelled);
		CHECK(a.Tick(20, true, "u2", false) == S::Fire);
	}
	{
		// unstaged (applied or undone elsewhere) mid-match: idle, nothing at the match's end
		AutoRestart a;
		a.Tick(0, true, "u1", true);
		CHECK(a.Tick(10, false, "", true) == S::Idle);
		CHECK(a.Tick(20, false, "", false) == S::Idle);
	}
	// CEMU_SMASH4_MODSYNC_RESTART: ask / off / 0 is the window's button only (the bridge then ticks "nothing staged": Idle)
	CHECK(AutoRestart::OnFor(nullptr) && AutoRestart::OnFor("") && AutoRestart::OnFor("auto") && AutoRestart::OnFor("on"));
	CHECK(!AutoRestart::OnFor("ask") && !AutoRestart::OnFor("off") && !AutoRestart::OnFor("0"));
	{
		AutoRestart a;
		const bool on = AutoRestart::OnFor("ask");
		for (uint64_t t = 0; t < 10000; t += 5)
			CHECK(a.Tick(t, on && true, "u1", t > 5000) == S::Idle);
	}
	// CEMU_SMASH4_MODSYNC_RESTART_DELAY: whole seconds of countdown; anything else none; at most 600 s
	CHECK(AutoRestart::OptionsFor(nullptr).countdownMs == 0 && AutoRestart::OptionsFor("").countdownMs == 0);
	CHECK(AutoRestart::OptionsFor("0").countdownMs == 0 && AutoRestart::OptionsFor("5").countdownMs == 5000);
	CHECK(AutoRestart::OptionsFor("12").countdownMs == 12000 && AutoRestart::OptionsFor("600").countdownMs == 600000);
	CHECK(AutoRestart::OptionsFor("601").countdownMs == 600000 && AutoRestart::OptionsFor("99999999999999999999999").countdownMs == 600000);
	CHECK(AutoRestart::OptionsFor("-3").countdownMs == 0 && AutoRestart::OptionsFor("5s").countdownMs == 0 &&
		AutoRestart::OptionsFor("2.5").countdownMs == 0 && AutoRestart::OptionsFor(" 5").countdownMs == 0 && AutoRestart::OptionsFor("abc").countdownMs == 0);
	CHECK(AutoRestart::OptionsFor("5").settleMs == 0);
	{
		// DELAY=5: the old countdown back (no settle): 5 s, a match in it stops it, it starts over after the match; Cancel in it
		AutoRestart a(AutoRestart::OptionsFor("5"));
		CHECK(a.Tick(0, true, "u1", false) == S::Countdown && a.RemainingMs() == 5000);
		CHECK(a.Tick(2500, true, "u1", false) == S::Countdown && a.RemainingMs() == 2500);
		CHECK(a.Tick(3000, true, "u1", true) == S::WaitMatch);
		CHECK(a.Tick(100000, true, "u1", false) == S::Countdown && a.RemainingMs() == 5000);
		CHECK(a.Tick(104999, true, "u1", false) == S::Countdown && a.RemainingMs() == 1);
		CHECK(a.Tick(105000, true, "u1", false) == S::Fire);
		AutoRestart c(AutoRestart::OptionsFor("5"));
		c.Tick(0, true, "u1", false);
		CHECK(c.Cancel() && c.Tick(6000, true, "u1", false) == S::Cancelled);
	}
	std::printf("0260 automatic restart without a wait: ok\n");
}
static void TestBootMarker()
{
	Workspace ws;
	ws.dir = s_tmp / "boot_ws";
	fsys::create_directories(ws.dir);
	const uint64_t now = NowMsSystem();
	BootMarker m;
	m.oldPid = 4242;
	m.writtenMs = now;
	m.host = std::string("Host\nname\x01 with a long tail ") + std::string(80, 'x');
	m.hostPid = 0x7E123456;
	std::string why;
	CHECKW(WriteBootMarker(ws, m, why), why);
	const std::string text = ReadText(BootMarkerFile(ws));
	CHECK(text.find('\x01') == std::string::npos && text.find("Hostname with") != std::string::npos);   // one line, no control characters
	BootMarker got;
	// the Cemu the old one started (its WAITPID): taken, removed
	CHECKW(TakeBootMarker(ws, 4242, now + 5000, got, why), why);
	CHECK(got.hostPid == 0x7E123456 && got.online && got.rejoin && got.oldPid == 4242 && got.host.size() <= 64 && got.host.rfind("Hostname", 0) == 0);
	CHECK(!fsys::exists(BootMarkerFile(ws)));
	// one-shot: the next start finds nothing
	CHECK(!TakeBootMarker(ws, 4242, now + 6000, got, why) && why.empty());
	// a start by hand (no WAITPID) drops a marker left by a restart that never came
	WriteBootMarker(ws, m, why);
	CHECK(!TakeBootMarker(ws, 0, now + 1000, got, why) && !why.empty() && !fsys::exists(BootMarkerFile(ws)));
	CHECK(!TakeBootMarker(ws, 4242, now + 2000, got, why));       // (gone)
	// another Cemu's marker, a stale one, a damaged one: dropped
	WriteBootMarker(ws, m, why);
	CHECK(!TakeBootMarker(ws, 999, now + 1000, got, why) && !fsys::exists(BootMarkerFile(ws)));
	WriteBootMarker(ws, m, why);
	CHECK(!TakeBootMarker(ws, 4242, now + 11ull * 60 * 1000, got, why) && why.find("too old") != std::string::npos);
	WriteText(BootMarkerFile(ws), "smash4-boot-online 1\npid nope\n", why);
	CHECK(!TakeBootMarker(ws, 4242, now, got, why) && !fsys::exists(BootMarkerFile(ws)));
	WriteText(BootMarkerFile(ws), "something else\n", why);
	CHECK(!TakeBootMarker(ws, 4242, now, got, why) && !fsys::exists(BootMarkerFile(ws)));
	// the room's choices kept: no rejoin, no Online
	m.rejoin = false;
	m.online = false;
	m.host.clear();
	m.hostPid = 0;
	WriteBootMarker(ws, m, why);
	CHECK(TakeBootMarker(ws, 4242, now + 100, got, why) && !got.rejoin && !got.online && got.host.empty() && got.hostPid == 0);
	std::printf("boot marker: ok (%s)\n", why.c_str());
}

int main(int argc, char** argv)
{
	s_tmp = fsys::path(argc > 1 ? argv[1] : "/tmp") / "modsync_test";
	fsys::remove_all(s_tmp);
	fsys::create_directories(s_tmp);
	if (argc > 2 && std::string(argv[2]) == "--two-process")
	{
		const int r = TwoProcess();
		std::printf(r ? "modsync two-process test: FAILED\n" : "modsync two-process test: ALL PASSED\n");
		return r ? 1 : 0;
	}
	TestSha();
	TestPaths();
	TestManifest();
	TestDelta();
	TestApply();
	TestPathRefusals();
	TestInterrupted();
	TestApplyLock();
	TestSecondCemuDuringApply();
	TestKilledApply();
	TestVerifyCatchesMismatch();
	TestWhere();
	TestTransfer();
	TestResume();
	TestAutoRestart();
	TestAutoRestart0260();                               // 0260
	TestBootMarker();
	TestSpeed();
	fsys::remove_all(s_tmp);
	std::printf(s_fail ? "modsync test: %d FAILED\n" : "modsync test: ALL PASSED%.0d\n", s_fail);
	return s_fail ? 1 : 0;
}
