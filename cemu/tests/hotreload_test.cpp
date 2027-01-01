// Tests for patches 0243 / 0244 (0245, 0246): hot reload of mod files (src/Cafe/Smash4/Smash4HotReload.cpp; docs/hot-reload-research.md).
//   run_hotreload_test.sh CEMU_TREE
// The resource table (built, parsed, compared as tools/rf_diff.py does), the watcher's debounce on a fake clock and listing, the plan's
// classification and refusals (a removed file, a loose file shorter than the table, a package's file, a new file with new files off), the table
// given to the game's refresh, the folder listing's priorities on real folders, and the guest steps on fake memory: a node found by path
// through the game's name table (back references and extensions too), its block replaced / its sizes set / left when locked, the ACMD swap
// over fake fighter and weapon holders (every set node and the holder's common word moved, the old buffer never freed), our buffers freed
// only with no holder, and the game's refresh called with the root, the length, the timestamp and the mutex as patch 0244 sets them.
#include "Cafe/Smash4/Smash4HotReload.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>
#include <zlib.h>

namespace HR = Smash4HotReload;
// 0272: no When::NextMatch (a file the running match holds is NextLoad); older trees' tests as they were
#ifdef SMASH4_HOTRELOAD_0272
#define HR_HELD HR::When::NextLoad
#else
#define HR_HELD HR::When::NextMatch
#endif
namespace fs = std::filesystem;

static int s_fail = 0, s_ok = 0;
#define CHECK(c)                                                                 \
	do                                                                           \
	{                                                                            \
		if (c)                                                                   \
			s_ok++;                                                              \
		else                                                                     \
		{                                                                        \
			s_fail++;                                                            \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);         \
		}                                                                        \
	} while (0)

static HR::Entry E(const std::string& path, uint32_t off, uint32_t cmp, uint32_t dec, uint32_t flags)
{
	HR::Entry e;
	e.path = path, e.off = off, e.cmp = cmp, e.dec = dec, e.flags = flags;
	return e;
}
static HR::Table Parse(const HR::Bytes& raw)
{
	HR::Table t;
	std::string why;
	if (!HR::ParseTable(raw, t, why))
		fprintf(stderr, "parse: %s\n", why.c_str());
	return t;
}

constexpr uint32_t F = HR::RF_FOLDER, P = HR::RF_PACKAGE, O = HR::RF_OVERRIDE;
static std::vector<HR::Entry> BaseEntries()
{
	return { E("data/", 0, 0, 0, F), E("data/fighter/", 0, 0, 0, F), E("data/fighter/mario/", 0, 0, 0, F | P),
		E("data/fighter/mario/model.nud", 0x80, 100, 300, 0), E("data/fighter/kirby/", 0, 0, 0, F),
		E("data/fighter/kirby/script/", 0, 0, 0, F | O), E("data/fighter/kirby/script/animcmd/", 0, 0, 0, F | O),
		E("data/fighter/kirby/script/animcmd/body/", 0, 0, 0, F | O), E("data/fighter/kirby/script/animcmd/body/game.bin", 0, 64, 64, O),
		E("data/fighter/kirby/script/msc/", 0, 0, 0, F | O), E("data/fighter/kirby/script/msc/kirby.mscsb", 0, 40, 40, O),
		E("data/param/", 0, 0, 0, F | O), E("data/param/fighter/", 0, 0, 0, F | O),
		E("data/param/fighter/fighter_param.bin", 0, 32, 32, O), E("data/effect/", 0, 0, 0, F | O), E("data/effect/ef_kirby.eff", 0, 24, 24, O) };
}

static void TestTable()
{
	const auto en = BaseEntries();
	const HR::Bytes raw = HR::BuildTable(en, 7);
	HR::Table t = Parse(raw);
	CHECK(t.ts == 7 && t.e.size() == en.size());
	bool same = true;
	for (size_t k = 0; k < en.size() && k < t.e.size(); k++)
		same = same && t.e[k].path == en[k].path && t.e[k].cmp == en[k].cmp && t.e[k].dec == en[k].dec && (t.e[k].flags & ~0xFFu) == en[k].flags;
	CHECK(same);
	CHECK(t.Find("data/fighter/kirby/script/msc/kirby.mscsb") != nullptr);
	CHECK(HR::PackageOf(t, "data/fighter/mario/model.nud") == "data/fighter/mario/");
	CHECK(HR::PackageOf(t, "data/fighter/kirby/script/animcmd/body/game.bin").empty());
	std::string why;
	HR::Table bad;
	HR::Bytes cut(raw.begin(), raw.begin() + raw.size() / 2);
	CHECK(!HR::ParseTable(cut, bad, why) && !why.empty());   // half-written
	CHECK(HR::KindOf("data/fighter/kirby/script/animcmd/body/game.bin") == HR::Kind::Acmd);
	CHECK(HR::KindOf("data/fighter/kirby/script/animcmd/weapon/finalcutter/effect.bin") == HR::Kind::Acmd);
	CHECK(HR::KindOf("data/param/fighter/fighter_param_common.bin") == HR::Kind::FighterParam);
	CHECK(HR::KindOf("data/fighter/kirby/motion/vl.mpb") == HR::Kind::Vl);
	CHECK(HR::KindOf("data/fighter/kirby/script/msc/kirby.mscsb") == HR::Kind::Msc);
	CHECK(HR::KindOf("data/effect/fighter/kirby/ef_kirby.eff") == HR::Kind::Effect);
	CHECK(HR::KindOf("data/fighter/kirby/model/body/c00/model.nud") == HR::Kind::Model);
	CHECK(HR::KindOf("data/sound/bank/fighter/se_kirby.nus3bank") == HR::Kind::Sound);
	CHECK(HR::KindOf("resource(us_en)") == HR::Kind::Table);

	// rf_diff.py's selftest, the same tables
	std::vector<HR::Entry> a = { E("data/", 0, 0, 0, F), E("data/fighter/", 0, 0, 0, F), E("data/fighter/mario/", 0, 0, 0, F | P),
		E("data/fighter/mario/game", 0x80, 100, 300, 0), E("data/fighter/mario/effect", 0x100, 50, 120, 0), E("data/fighter/kirby/", 0, 0, 0, F),
		E("data/fighter/kirby/a", 0, 40, 40, O), E("data/fighter/kirby/b", 0, 60, 60, O) };
	std::vector<HR::Entry> b = a;
	b[3] = E("data/fighter/mario/game", 0x80, 120, 320, 0);
	b[4] = E("data/fighter/mario/effect", 0x180, 50, 120, 0);
	b[6] = E("data/fighter/kirby/a", 0, 30, 30, O);
	b[7] = E("data/fighter/kirby/b", 0, 80, 80, O);
	b.push_back(E("data/fighter/kirby/c", 0, 10, 10, O));
	const auto d = HR::DiffTables(Parse(HR::BuildTable(a, 0)), Parse(HR::BuildTable(b, 1)));
	std::map<std::string, HR::TableChange> by;
	for (const auto& c : d)
		by[c.path] = c;
	CHECK(d.size() == 5);
	CHECK(by["data/fighter/kirby/a"].note.find("(hang)") != std::string::npos);
	CHECK(by["data/fighter/kirby/b"].note.find("old 60 bytes") != std::string::npos);
	CHECK(by["data/fighter/mario/effect"].note.find("inside data/fighter/mario/") != std::string::npos);
	CHECK(by["data/fighter/kirby/c"].type == HR::TableChange::Added);
	auto c = a;
	c.erase(c.begin() + 7);
	const auto d2 = HR::DiffTables(Parse(HR::BuildTable(a, 0)), Parse(HR::BuildTable(c, 0)));
	CHECK(d2.size() == 1 && d2[0].type == HR::TableChange::Removed && d2[0].path == "data/fighter/kirby/b");
}

// ---- the watcher on a fake clock ----
static void TestWatcher()
{
	int64_t now = 0;
	HR::Listing disk;
	std::map<std::string, uint64_t> content;   // path -> its bytes' hash
	auto put = [&](const std::string& p, uint64_t size, uint64_t hash) {
		HR::DiskFile f;
		f.size = size;
		f.mtime = now + 1;
		f.host = p;
		disk[p] = f;
		content[p] = hash;
	};
	put("resource(us_en)", 100, 1);
	put("data/fighter/kirby/script/animcmd/body/game.bin", 64, 10);
	put("data/fighter/kirby/script/msc/kirby.mscsb", 40, 20);
	HR::Watcher::Options o;
	o.settleMs = 1500;
	o.tableGraceMs = 4000;
	o.nowMs = [&] { return now; };
	o.list = [&](HR::Listing& l, std::string&) {
		l = disk;
		return true;
	};
	o.hash = [&](const HR::DiskFile& f, uint64_t& h) {
		h = content[f.host.generic_string()];
		return true;
	};
	HR::Watcher w(o);
	std::string why, note;
	CHECK(w.Start(why));
	std::set<std::string> ch;
	HR::Listing l;
	now = 500;
	CHECK(!w.Poll(ch, l, note));                       // nothing changed
	// an export: the scripts first, the table last; polls in between see no settled batch
	now = 1000;
	put("data/fighter/kirby/script/animcmd/body/game.bin", 72, 11);
	CHECK(!w.Poll(ch, l, note));
	now = 1800;
	put("data/fighter/kirby/script/msc/kirby.mscsb", 40, 20);   // rewritten with the same bytes (a new time)
	CHECK(!w.Poll(ch, l, note));
	now = 2600;
	put("resource(us_en)", 104, 2);
	CHECK(!w.Poll(ch, l, note));
	now = 3500;
	CHECK(!w.Poll(ch, l, note));                       // 900 ms after the last change: not settled
	now = 4200;
	CHECK(w.Poll(ch, l, note));                        // settled
	CHECK(ch.size() == 1 && ch.count("data/fighter/kirby/script/animcmd/body/game.bin"));   // the same-bytes rewrite isn't a change
	CHECK(note == "the table changed");
	w.Accept(l);
	now = 6000;
	CHECK(!w.Poll(ch, l, note));                       // accepted: nothing more
	// a hand copy with no table change: waits for the table, then goes after the grace
	now = 7000;
	put("data/effect/ef_kirby.eff", 24, 30);
	CHECK(!w.Poll(ch, l, note));
	now = 9000;
	CHECK(!w.Poll(ch, l, note) && note == "waiting for the table");
	now = 13000;
	CHECK(w.Poll(ch, l, note) && ch.count("data/effect/ef_kirby.eff") && note.empty());
	w.Accept(l);
	// a file removed: a change (the plan refuses it)
	now = 15000;
	disk.erase("data/fighter/kirby/script/msc/kirby.mscsb");
	put("resource(us_en)", 100, 3);
	CHECK(!w.Poll(ch, l, note));
	now = 17000;
	CHECK(w.Poll(ch, l, note) && ch.count("data/fighter/kirby/script/msc/kirby.mscsb"));
	// only times touched: no batch
	w.Accept(l);
	now = 18000;
	put("data/fighter/kirby/script/animcmd/body/game.bin", 72, 11);
	CHECK(!w.Poll(ch, l, note));
	now = 25000;
	CHECK(!w.Poll(ch, l, note));
	CHECK(!w.Poll(ch, l, note));
}

// ---- the plan ----
struct Files
{
	std::map<std::string, HR::Bytes> bytes;
	HR::Listing Listing() const
	{
		HR::Listing l;
		for (auto& [p, b] : bytes)
		{
			HR::DiskFile f;
			f.size = b.size();
			f.host = p;
			l[p] = f;
		}
		return l;
	}
	HR::ReadFn Read() const
	{
		return [this](const HR::DiskFile& f, HR::Bytes& out, std::string& why) {
			auto it = bytes.find(f.host.generic_string());
			if (it == bytes.end())
			{
				why = "gone";
				return false;
			}
			out = it->second;
			return true;
		};
	}
};
static HR::Bytes Acmd(uint32_t size, uint8_t fill)
{
	HR::Bytes b(size, fill);
	memcpy(b.data(), "ACMD\0\0\0\2", 8);
	return b;
}

static void TestPlan()
{
	auto en = BaseEntries();
	const HR::Table live = Parse(HR::BuildTable(en, 0));
	Files fs0;
	fs0.bytes["data/fighter/kirby/script/animcmd/body/game.bin"] = Acmd(64, 1);
	fs0.bytes["data/fighter/kirby/script/msc/kirby.mscsb"] = HR::Bytes(40, 2);
	fs0.bytes["data/param/fighter/fighter_param.bin"] = HR::Bytes(32, 3);
	fs0.bytes["data/effect/ef_kirby.eff"] = HR::Bytes(24, 4);
	fs0.bytes["data/fighter/mario/packed"] = HR::Bytes(0x200, 5);

	// same-size changes, no table change: ACMD and params at the reset, MSC and the effect at the next match
	{
		Files f = fs0;
		f.bytes["data/fighter/kirby/script/animcmd/body/game.bin"] = Acmd(64, 9);
		f.bytes["data/param/fighter/fighter_param.bin"] = HR::Bytes(32, 8);
		f.bytes["data/fighter/kirby/script/msc/kirby.mscsb"] = HR::Bytes(40, 7);
		f.bytes["data/effect/ef_kirby.eff"] = HR::Bytes(24, 6);
		const HR::Plan p = HR::MakePlan(live, nullptr, f.Listing(), { "data/fighter/kirby/script/animcmd/body/game.bin",
			"data/param/fighter/fighter_param.bin", "data/fighter/kirby/script/msc/kirby.mscsb", "data/effect/ef_kirby.eff" }, f.Read(), true);
		CHECK(!p.fatal && p.items.size() == 4 && p.refused.empty());
		std::map<std::string, HR::When> w;
		for (const auto& it : p.items)
			w[it.path] = it.when;
		CHECK(w["data/fighter/kirby/script/animcmd/body/game.bin"] == HR::When::Reset);
		CHECK(w["data/param/fighter/fighter_param.bin"] == HR::When::Reset);
		CHECK(w["data/fighter/kirby/script/msc/kirby.mscsb"] == HR_HELD);
		CHECK(w["data/effect/ef_kirby.eff"] == HR_HELD);
		CHECK(p.Count(HR::When::Reset) == 2);
		CHECK(p.Line().find("2 at the next training reset") != std::string::npos);
#ifdef SMASH4_HOTRELOAD_0272
		// 0272: no "next match" anywhere in the plan: the held files' reason says they're in use and load when the training starts again
		CHECK(p.Line() == "4 file(s) changed, 2 at the next training reset, 2 when the game next loads them");
		for (const auto& it : p.items)
			CHECK(it.why.find("next match") == std::string::npos && std::string(HR::WhenName(it.when)) != "next match");
		for (const auto& it : p.items)
			if (it.kind == HR::Kind::Msc || it.kind == HR::Kind::Effect)
				CHECK(it.why.find("in use by the running match, so a reset can't swap it") != std::string::npos &&
					it.why.find("start the training again") != std::string::npos);
#endif
	}
	// a longer file with the table updated: a size change, at the reset
	{
		Files f = fs0;
		f.bytes["data/fighter/kirby/script/animcmd/body/game.bin"] = Acmd(96, 9);
		auto e2 = en;
		e2[8].cmp = e2[8].dec = 96;
		const HR::Table now = Parse(HR::BuildTable(e2, 0));
		const HR::Plan p = HR::MakePlan(live, &now, f.Listing(), { "data/fighter/kirby/script/animcmd/body/game.bin" }, f.Read(), true);
		CHECK(!p.fatal && p.items.size() == 1 && p.items[0].sizeChanged && p.items[0].data.size() == 96 && p.items[0].when == HR::When::Reset);
		CHECK(p.tableChanged);
	}
	// a shorter file, the table not updated: refused (with the hang warning); a longer one not updated: refused too
	{
		Files f = fs0;
		f.bytes["data/fighter/kirby/script/animcmd/body/game.bin"] = Acmd(48, 9);
		f.bytes["data/effect/ef_kirby.eff"] = HR::Bytes(30, 6);
		const HR::Plan p = HR::MakePlan(live, nullptr, f.Listing(), { "data/fighter/kirby/script/animcmd/body/game.bin", "data/effect/ef_kirby.eff" },
			f.Read(), true);
		CHECK(!p.fatal && p.items.empty() && p.refused.size() == 2);
		bool hang = false;
		for (const auto& r : p.refused)
			hang = hang || (r.find("game.bin") != std::string::npos && r.find("hang") != std::string::npos);
		CHECK(hang);
	}
	// a file removed from the folder that the table still lists: nothing applied
	{
		Files f = fs0;
		f.bytes.erase("data/fighter/kirby/script/msc/kirby.mscsb");
		f.bytes["data/fighter/kirby/script/animcmd/body/game.bin"] = Acmd(64, 9);
		const HR::Plan p = HR::MakePlan(live, nullptr, f.Listing(), { "data/fighter/kirby/script/msc/kirby.mscsb",
			"data/fighter/kirby/script/animcmd/body/game.bin" }, f.Read(), true);
		CHECK(p.fatal && p.fatalWhy.find("kirby.mscsb") != std::string::npos);
		CHECK(p.Count(HR::When::Reset) == 0 && p.Count(HR::When::Refused) == 1);
		CHECK(p.Line().rfind("nothing loaded", 0) == 0);
	}
	// a file removed from the table (and the folder): nothing applied
	{
		Files f = fs0;
		f.bytes.erase("data/effect/ef_kirby.eff");
		auto e2 = en;
		e2.pop_back();
		const HR::Table now = Parse(HR::BuildTable(e2, 0));
		const HR::Plan p = HR::MakePlan(live, &now, f.Listing(), { "data/effect/ef_kirby.eff" }, f.Read(), true);
		CHECK(p.fatal && p.fatalWhy.find("removed from the table") != std::string::npos);
	}
	// new files: next load with the game's refresh, a restart without; one not in the table: refused
	{
		Files f = fs0;
		f.bytes["data/fighter/kirby/script/animcmd/body/new.bin"] = Acmd(16, 1);
		f.bytes["data/fighter/kirby/stray.bin"] = HR::Bytes(8, 1);
		auto e2 = en;
		e2.insert(e2.begin() + 9, E("data/fighter/kirby/script/animcmd/body/new.bin", 0, 16, 16, O));
		const HR::Table now = Parse(HR::BuildTable(e2, 0));
		const std::set<std::string> ch = { "data/fighter/kirby/script/animcmd/body/new.bin", "data/fighter/kirby/stray.bin" };
		const HR::Plan p = HR::MakePlan(live, &now, f.Listing(), ch, f.Read(), true);
		CHECK(!p.fatal && p.items.size() == 1 && p.items[0].isNew && p.items[0].when == HR::When::NextLoad && p.refused.size() == 1);
		const HR::Plan q = HR::MakePlan(live, &now, f.Listing(), ch, f.Read(), false);
		CHECK(q.items.size() == 1 && q.items[0].when == HR::When::Restart);
		// the live table after it: the new entry in
		HR::Table l2 = live;
		HR::ApplyToLive(l2, p, { "data/fighter/kirby/script/animcmd/body/new.bin" });
		CHECK(l2.Find("data/fighter/kirby/script/animcmd/body/new.bin") != nullptr && l2.e.size() == live.e.size() + 1);
		// the table the game's refresh gets: the running game's entries as they are, the new one in; its entries in the live order
		auto e3 = e2;
		e3[8].cmp = e3[8].dec = 96;                    // game.bin changed too: the refresh must not see it (our node work's)
		HR::Bytes crafted;
		uint32_t added = 0;
		std::string why;
		CHECK(HR::CraftTable(HR::BuildTable(e3, 0), live, 0x1234, crafted, added, why));
		const HR::Table ct = Parse(crafted);
		CHECK(added == 1 && ct.ts == 0x1234 && ct.e.size() == e3.size());
		CHECK(ct.Find("data/fighter/kirby/script/animcmd/body/game.bin") && ct.Find("data/fighter/kirby/script/animcmd/body/game.bin")->cmp == 64);
		CHECK(ct.Find("data/fighter/kirby/script/animcmd/body/new.bin") && ct.Find("data/fighter/kirby/script/animcmd/body/new.bin")->cmp == 16);
		CHECK(HR::DiffTables(live, ct).size() == 1);   // only the new file
		auto e4 = en;
		std::swap(e4[13], e4[15]);
		CHECK(!HR::OrderKept(live, Parse(HR::BuildTable(e4, 0)), why));
		CHECK(!HR::CraftTable(HR::BuildTable(e4, 0), live, 1, crafted, added, why));
	}
	// a package's file: refused (a restart); a compressed loose file: inflated to the table's size
	{
		Files f = fs0;
		HR::Bytes plain(200, 0x41);
		uLongf cl = compressBound(200);
		HR::Bytes comp(cl);
		compress2(comp.data(), &cl, plain.data(), 200, 6);
		comp.resize(cl);
		f.bytes["data/effect/ef_kirby.eff"] = comp;
		auto e2 = en;
		e2.back().cmp = (uint32_t)cl;
		e2.back().dec = 200;
		const HR::Table now = Parse(HR::BuildTable(e2, 0));
		const HR::Plan p = HR::MakePlan(live, &now, f.Listing(), { "data/effect/ef_kirby.eff", "data/fighter/mario/model.nud" }, f.Read(), true);
		CHECK(p.items.size() == 1 && p.items[0].data == plain);
		const HR::Plan q = HR::MakePlan(live, nullptr, f.Listing(), { "data/fighter/mario/model.nud" }, f.Read(), true);
		CHECK(q.items.empty());
	}
	// 0221's files: a restart
	{
		auto e2 = en;
		e2.push_back(E("data/ui/", 0, 0, 0, F | O));
		e2.push_back(E("data/ui/message/", 0, 0, 0, F | O));
		e2.push_back(E("data/ui/message/menu.msbt", 0, 10, 10, O));
		const HR::Table l2 = Parse(HR::BuildTable(e2, 0));
		Files f = fs0;
		f.bytes["data/ui/message/menu.msbt"] = HR::Bytes(10, 1);
		const HR::Plan p = HR::MakePlan(l2, nullptr, f.Listing(), { "data/ui/message/menu.msbt" }, f.Read(), true);
		CHECK(p.items.size() == 1 && p.items[0].when == HR::When::Restart);
	}
}

static void TestListRoots(const fs::path& out)
{
	const fs::path a = out / "packA" / "content" / "patch", b = out / "packB" / "content" / "patch", t = out / "title" / "content" / "patch";
	for (const fs::path& d : { a, b, t })
		fs::create_directories(d / "data" / "x");
	auto put = [](const fs::path& p, size_t n) {
		std::ofstream(p, std::ios::binary) << std::string(n, 'z');
	};
	put(a / "data" / "x" / "one.bin", 10);
	put(b / "data" / "x" / "one.bin", 20);
	put(t / "data" / "x" / "one.bin", 30);
	put(t / "data" / "x" / "two.bin", 40);
	put(b / "data" / "x" / "three.bin", 50);
	put(a / "data" / "x" / "three.bin", 60);
	HR::Listing l;
	std::string why;
	// A and B at the same priority: the first (Cemu's redirect keeps the first added); the title's folder under both
	CHECK(HR::ListRoots({ { a, 100, true, "pack:A" }, { b, 100, true, "pack:B" }, { t, INT32_MIN, false, "title" } }, l, why));
	CHECK(l.size() == 3 && l["data/x/one.bin"].size == 10 && l["data/x/two.bin"].size == 40 && !l["data/x/two.bin"].redirect);
	CHECK(HR::ListRoots({ { a, 100, true, "pack:A" }, { b, 200, true, "pack:B" }, { t, INT32_MIN, false, "title" } }, l, why));
	CHECK(l["data/x/one.bin"].size == 20 && l["data/x/three.bin"].size == 50 && l["data/x/one.bin"].priority == 200);
	// the real watcher on those folders: a change seen, settled on the real clock
	HR::Watcher::Options o;
	o.roots = { { a, 100, true, "pack:A" }, { t, INT32_MIN, false, "title" } };
	o.settleMs = 200;
	o.tableGraceMs = 0;
	HR::Watcher w(o);
	CHECK(w.Start(why));
	put(a / "data" / "x" / "one.bin", 11);
	std::set<std::string> ch;
	HR::Listing got;
	std::string note;
	bool seen = false;
	for (int k = 0; k < 40 && !seen; k++)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		seen = w.Poll(ch, got, note);
	}
	CHECK(seen && ch.size() == 1 && ch.count("data/x/one.bin"));
	CHECK(HR::Scrub("x") == "x");
}

// ---- fake guest memory ----
struct FakeGuest final : HR::Guest
{
	static constexpr uint32_t BASE = 0x10000000, SIZE = 0x800000;
	std::vector<uint8_t> m = std::vector<uint8_t>(SIZE, 0);
	uint32_t heap = 0x10700000, resHeap = 0x10780000;
	std::vector<uint32_t> freedBlocks, deleted;
	std::vector<std::pair<uint32_t, uint32_t>> owners;
	uint32_t locks = 0, unlocks = 0, maxDepth = 0, depth = 0, refreshCalls = 0, refreshTs = 0;
	std::string refreshRoot;
	uint32_t refreshLen = 0;
	bool failAlloc = false;
	// 0261: the game's Resource constructor (path -> node), its parse (object, Resource) and release, as the game does them
	std::map<std::string, uint32_t> resNodes;
	std::vector<uint32_t> parsedObjs;
	uint32_t resCtors = 0, resDtors = 0;
	bool Mapped(uint32_t a, uint32_t n) override { return a >= BASE && (uint64_t)a + n <= (uint64_t)BASE + SIZE; }
	uint8_t R8(uint32_t a) override { return m[a - BASE]; }
	uint16_t R16(uint32_t a) override { return (uint16_t)(m[a - BASE] << 8 | m[a - BASE + 1]); }
	uint32_t R32(uint32_t a) override { return (uint32_t)R16(a) << 16 | R16(a + 2); }
	void W16(uint32_t a, uint16_t v) override { m[a - BASE] = (uint8_t)(v >> 8), m[a - BASE + 1] = (uint8_t)v; }
	void W32(uint32_t a, uint32_t v) override { W16(a, (uint16_t)(v >> 16)), W16(a + 2, (uint16_t)v); }
	void Write(uint32_t a, const uint8_t* d, size_t n) override { memcpy(&m[a - BASE], d, n); }
	void Str(uint32_t a, const std::string& s) { Write(a, (const uint8_t*)s.c_str(), s.size() + 1); }
	uint32_t Call(uint32_t fn, std::vector<uint32_t> a) override
	{
		a.resize(6, 0);
		using namespace HR::A;
		switch (fn)
		{
		case NODE_ALIGN: return 0x40;
		case NODE_ALLOC:
		{
			if (failAlloc)
				return 0;
			const uint32_t r = resHeap;
			resHeap += (a[1] + 0x3F) & ~0x3Fu;
			return r;
		}
		case BLOCK_FREE: freedBlocks.push_back(a[1]); return 0;
		case NODE_FREE_DATA: freedBlocks.push_back(R32(a[1] + 0x14)); W32(a[1] + 0x14, 0); return 0;
		case NODE_HEAP: return 0x10001000;
		case NODE_OWNER: owners.push_back({ a[1], a[2] }); return 0;
		case NEW:
		{
			const uint32_t r = heap;
			heap += (a[0] + 0x3F) & ~0x3Fu;
			return r;
		}
		case DEL: deleted.push_back(a[0]); return 0;
		case ACMD_SET:                                 // the game's: the first node reused, +4 == 2 converted
		{
			const uint32_t node = R32(a[0]);
			W32(node, a[1]);
			W32(node + 4, 0);
			if (R32(a[1] + 4) == 2)
				W32(a[1] + 4, 1);
			return 0;
		}
		case DEV_REFRESH:
		{
			refreshCalls++;
			const uint32_t ctx = a[0];
			refreshLen = R32(ctx + CTX_DEVPATH_LEN);
			HR::ReadFixedString(*this, ctx + CTX_ROOT_STR, refreshRoot);
			if (refreshLen && depth)                    // the game's: needs the length and the lock (it unlocks / relocks)
				W32(ctx + CTX_TS, refreshTs);
			return 0;
		}
#ifdef SMASH4_HOTRELOAD_0261
		case RES_CTOR:
		{
			resCtors++;
			std::string p;
			for (uint32_t k = a[1]; R8(k); k++)
				p += (char)R8(k);
			W32(a[0], resNodes.count(p) ? resNodes[p] : 0);
			return a[0];
		}
		case PARAM_PARSE:                              // the game's: the node kept at +0, the first value read (bytes 9 - 12), ok at +8
		{
			const uint32_t node = R32(a[1]), data = R32(node + 0x14);
			parsedObjs.push_back(a[0]);
			W32(a[0] + PARAM_NODE, node);
			W32(a[0] + 0x24, R32(data + 9));
			m[a[0] + PARAM_OK - BASE] = 1;
			return 0;
		}
		case RES_DTOR: resDtors++; return 0;
#endif
		case 0x04B80698: locks++, depth++, maxDepth = (std::max)(maxDepth, depth); return 0;
		case 0x04B80A68: unlocks++, depth--; return 0;
		}
		fprintf(stderr, "unexpected call 0x%08x\n", fn);
		return 0;
	}
	void Log(const std::string&) override {}
};

// a resource tree in fake memory: the root ("data/"), folders and files, names through the name table (one back reference, extensions)
struct Tree
{
	FakeGuest& g;
	uint32_t ctx = 0x10500000, next = 0x10200000, chunk = 0x10300000, chunkAt = 4;
	std::map<std::string, uint32_t> nodes;
	explicit Tree(FakeGuest& gg) : g(gg)
	{
		g.W32(HR::A::CTX_PTR, ctx);
		const uint32_t nt = ctx + HR::A::CTX_NAMES;
		g.W32(nt + 0x408, 0x10310000);                 // the chunk table
		g.W32(0x10310000, chunk);                      // chunk 0
		// extension 1 = ".bin", 2 = ".mscsb"
		g.W32(nt + 4 * 1, Name(".bin"));
		g.W32(nt + 4 * 2, Name(".mscsb"));
		g.W32(ctx + HR::A::CTX_MUTEX, 0x10001100);
		g.m[ctx + HR::A::CTX_IDLE - FakeGuest::BASE] = 1;
		g.W32(ctx + HR::A::CTX_REGION, 7);
		g.Str(ctx + HR::A::CTX_REGION + 4, "(us_en)");
		const uint32_t root = Node(0, Name("data/"));
		g.W32(root + 4, root);
		g.W32(ctx + HR::A::CTX_ROOT, root);
		nodes["data/"] = root;
	}
	uint32_t Name(const std::string& s)
	{
		const uint32_t off = chunkAt - 4;
		g.Str(chunk + chunkAt, s);
		chunkAt += (uint32_t)s.size() + 1;
		return off;                                     // chunk 0: (0 << 13) | off
	}
	uint32_t Node(uint32_t parent, uint32_t nameInfo)
	{
		const uint32_t n = next;
		next += 0x30;
		g.W32(n + 4, parent);
		g.W32(n + 0x18, nameInfo);
		if (parent)
		{
			g.W32(n + 0xC, g.R32(parent + 8));
			g.W32(parent + 8, n);
		}
		return n;
	}
	uint32_t Add(const std::string& path, uint32_t nameInfo)
	{
		const size_t s = path.find_last_of('/', path.size() - 2);
		const uint32_t n = Node(nodes.at(path.substr(0, s + 1)), nameInfo);
		nodes[path] = n;
		return n;
	}
	uint32_t Folder(const std::string& path)
	{
		const size_t s = path.find_last_of('/', path.size() - 2);
		return Add(path, Name(path.substr(s + 1)));
	}
	// a back reference: "anim" + "cmd/" from "animal/"'s first 4 + 0 bytes (b0 = len - 4 = 0, distance)
	uint32_t FolderBackRef(const std::string& path, uint32_t target, const std::string& rest)
	{
		const uint32_t here = chunkAt - 4;
		const uint32_t dist = here - target;
		const uint8_t hdr[2] = { (uint8_t)(((dist >> 8) << 6) | 0), (uint8_t)dist };
		g.Write(chunk + chunkAt, hdr, 2);
		g.Str(chunk + chunkAt + 2, rest);
		chunkAt += 2 + (uint32_t)rest.size() + 1;
		return Add(path, here | 0x800000);
	}
	uint32_t File(const std::string& path, uint32_t ext, uint32_t size, uint32_t data, uint16_t flags, uint16_t lock)
	{
		const size_t s = path.find_last_of('/');
		std::string leaf = path.substr(s + 1);
		leaf = leaf.substr(0, leaf.find('.'));
		const uint32_t n = Add(path, Name(leaf) | ext << 24);
		g.W16(n + 0x10, flags);
		g.W16(n + 0x1E, lock);
		g.W32(n + 0x14, data);
		g.W32(n + 0x24, size);
		g.W32(n + 0x28, size);
		return n;
	}
};

static HR::Item ItemFor(const std::string& path, const HR::Bytes& data)
{
	HR::Item it;
	it.path = path;
	it.kind = HR::KindOf(path);
	it.data = data;
	it.now.path = path;
	it.now.cmp = it.now.dec = (uint32_t)data.size();
	return it;
}

static void TestGuest()
{
	FakeGuest g;
	Tree t(g);
	t.Folder("data/fighter/");
	t.Folder("data/fighter/kirby/");
	t.Folder("data/fighter/kirby/script/");
	const uint32_t animal = t.chunkAt - 4;
	t.Name("animal/");
	t.FolderBackRef("data/fighter/kirby/script/animcmd/", animal, "cmd/");
	t.Folder("data/fighter/kirby/script/animcmd/body/");
	t.Folder("data/fighter/common/");
	t.Folder("data/fighter/common/script/");
	t.Folder("data/fighter/common/script/animcmd/");
	t.Folder("data/fighter/kirby/script/msc/");
	const uint32_t oldGame = 0x10400000, oldEffect = 0x10401000, common = 0x10402000, oldWeapon = 0x10403000;
	const uint32_t game = t.File("data/fighter/kirby/script/animcmd/body/game.bin", 1, 64, oldGame, 8, 1);
	const uint32_t effect = t.File("data/fighter/kirby/script/animcmd/body/effect.bin", 1, 64, oldEffect, 8, 1);
	const uint32_t cgame = t.File("data/fighter/common/script/animcmd/game.bin", 1, 64, common, 8, 0x8001);
	const uint32_t msc = t.File("data/fighter/kirby/script/msc/kirby.mscsb", 2, 40, 0, 0, 0);
	t.Folder("data/fighter/kirby/script/animcmd/weapon/");
	t.Folder("data/fighter/kirby/script/animcmd/weapon/finalcutter/");
	const uint32_t wgame = t.File("data/fighter/kirby/script/animcmd/weapon/finalcutter/game.bin", 1, 64, oldWeapon, 8, 1);
	// the paths, and a node by path
	std::string p;
	CHECK(HR::NodePath(g, t.ctx, game, p) && p == "data/fighter/kirby/script/animcmd/body/game.bin");
	CHECK(HR::NodePath(g, t.ctx, msc, p) && p == "data/fighter/kirby/script/msc/kirby.mscsb");
	CHECK(HR::FindNode(g, t.ctx, "data/fighter/kirby/script/animcmd/body/effect.bin") == effect);
	CHECK(HR::FindNode(g, t.ctx, "data/fighter/kirby/script/msc/kirby.mscsb") == msc);
	CHECK(HR::FindNode(g, t.ctx, "data/fighter/kirby/script/animcmd/body/missing.bin") == 0);
	CHECK(HR::FindNode(g, t.ctx, "data/fighter/common/script/animcmd/game.bin") == cgame);

	// RefreshNode: not loaded -> sizes; loaded, locked -> deferred; loaded, not locked -> a new block, the old freed, sizes
	std::string why;
	const HR::Item mi = ItemFor("data/fighter/kirby/script/msc/kirby.mscsb", HR::Bytes(48, 5));
	CHECK(HR::RefreshNode(g, t.ctx, msc, mi, why) == HR::NodeResult::Sized && g.R32(msc + 0x24) == 48 && g.R32(msc + 0x28) == 48);
	const HR::Item gi = ItemFor("data/fighter/kirby/script/animcmd/body/game.bin", Acmd(80, 6));
	CHECK(HR::RefreshNode(g, t.ctx, game, gi, why) == HR::NodeResult::Deferred && g.R32(game + 0x14) == oldGame);
	g.W16(game + 0x1E, 0);
	CHECK(HR::RefreshNode(g, t.ctx, game, gi, why) == HR::NodeResult::Replaced);
	const uint32_t nb = g.R32(game + 0x14);
	CHECK(nb != oldGame && g.R32(game + 0x28) == 80 && g.R32(nb) == 0x41434D44 && g.R8(nb + 79) == 6);
	CHECK(g.freedBlocks.size() == 1 && g.freedBlocks[0] == oldGame && g.owners.size() == 1 && g.owners[0].first == nb);
	CHECK(g.R16(game + 0x1E) == 0);                   // the lock word as it was
	CHECK(HR::RefreshNode(g, t.ctx, game, gi, why) == HR::NodeResult::Same);
	g.failAlloc = true;
	const HR::Item gi2 = ItemFor("data/fighter/kirby/script/animcmd/body/game.bin", Acmd(80, 7));
	CHECK(HR::RefreshNode(g, t.ctx, game, gi2, why) == HR::NodeResult::Failed && g.R32(game + 0x14) == nb);
	g.failAlloc = false;
	g.W32(game + 0x14, oldGame);                      // (back as the swap test wants it)
	g.W16(game + 0x1E, 1);

	// the ACMD swap over fake holders: fighter slot 3 (kirby) and the weapon slot 5 (finalcutter)
	const uint32_t fh = 0x10100000, wh = 0x10110000, nodes = 0x10120000;
	g.W32(HR::A::FIGHTER_HOLDER, fh);
	g.W32(HR::A::WEAPON_HOLDER, wh);
	for (uint32_t s = 0; s < 16; s++)
		g.W32(fh + s * 0x40, 0xFFFFFFFF);
	for (uint32_t s = 0; s < 0x80; s++)
		g.W32(wh + s * 0x28, 0xFFFFFFFF);
	const uint32_t slot = fh + 3 * 0x40;
	g.W32(slot, 3);
	g.W32(slot + 4, 1);
	g.W32(slot + 0x10, game);                         // game.bin: {game, next} -> {common, 0}
	g.W32(slot + 0x14, nodes);
	g.W32(nodes, oldGame), g.W32(nodes + 4, nodes + 8), g.W32(nodes + 8, common), g.W32(nodes + 12, 0);
	g.W32(slot + 0x28, effect);                       // effect.bin: {effect, 0}
	g.W32(slot + 0x2C, nodes + 0x10);
	g.W32(nodes + 0x10, oldEffect), g.W32(nodes + 0x14, 0);
	g.W32(fh + 0x410, cgame), g.W32(fh + 0x430, common);   // the holder's common game.bin
	const uint32_t ws = wh + 5 * 0x28;
	g.W32(ws, 5), g.W32(ws + 4, 2), g.W32(ws + 0x10, wgame), g.W32(ws + 0x14, nodes + 0x20);
	g.W32(nodes + 0x20, oldWeapon), g.W32(nodes + 0x24, 0);
	// a second fighter slot sharing the common file
	const uint32_t slot2 = fh + 7 * 0x40;
	g.W32(slot2, 9), g.W32(slot2 + 4, 1), g.W32(slot2 + 0x14, nodes + 0x30);
	g.W32(nodes + 0x30, 0x10404000), g.W32(nodes + 0x34, nodes + 0x38), g.W32(nodes + 0x38, common), g.W32(nodes + 0x3C, 0);

	const HR::Item wi = ItemFor("data/fighter/kirby/script/animcmd/weapon/finalcutter/game.bin", Acmd(32, 8));
	const HR::Item ci = ItemFor("data/fighter/common/script/animcmd/game.bin", Acmd(40, 9));
	HR::Item bad = ItemFor("data/fighter/kirby/script/animcmd/body/effect.bin", HR::Bytes(32, 0));
	std::vector<uint32_t> ours;
	const HR::SwapResult r = HR::SwapAcmd(g, t.ctx, { { gi.path, &gi }, { wi.path, &wi }, { ci.path, &ci }, { bad.path, &bad } }, ours);
	CHECK(r.swapped == 3 && r.failed == 1 && ours.size() == 3);
	CHECK(g.R32(nodes) != oldGame && g.R32(g.R32(nodes) + 4) == 1);           // converted by the "game"
	CHECK(g.R32(nodes + 8) != common && g.R32(nodes + 0x38) == g.R32(nodes + 8) && g.R32(fh + 0x430) == g.R32(nodes + 8));
	CHECK(g.R32(nodes + 0x20) != oldWeapon);
	CHECK(g.R32(nodes + 0x10) == oldEffect);           // not an ACMD file (+4 isn't 2): left
	CHECK(g.R32(slot + 0x14) == nodes && g.R32(nodes + 4) == nodes + 8);      // the set heads and the chain as they were
	CHECK(g.R32(game + 0x14) == oldGame);              // the node's block untouched (in use: the next set-up's)
	bool oldFreed = false;
	for (uint32_t d : g.deleted)
		oldFreed = oldFreed || d == oldGame || d == common || d == oldWeapon;
	CHECK(!oldFreed && g.deleted.size() == 3);         // only the 3 scratch heads
	// a second change of the same file: found by the set's pointer (ours), swapped again
	const uint32_t mine = g.R32(nodes);
	const HR::Item gi3 = ItemFor(gi.path, Acmd(88, 3));
	const HR::SwapResult r2 = HR::SwapAcmd(g, t.ctx, { { gi3.path, &gi3 } }, ours);
	CHECK(r2.swapped == 1 && g.R32(nodes) != mine && ours.size() == 4);
	// our buffers: kept while a holder exists, freed when none does
	CHECK(!HR::FreeOurs(g, ours, why) && ours.size() == 4);
	g.W32(HR::A::FIGHTER_HOLDER, 0);
	g.W32(HR::A::WEAPON_HOLDER, 0);
	const size_t before = g.deleted.size();
	CHECK(HR::FreeOurs(g, ours, why) && ours.empty() && g.deleted.size() == before + 4);

	// the game's refresh: the root, the length for the call only, the timestamp, the lock
	g.refreshTs = 0x777;
	HR::DevRefreshResult dr = HR::DevRefresh(g, t.ctx, 0x777, 0x04B80698, 0x04B80A68, nullptr);
	CHECK(dr.ran && g.refreshCalls == 1 && g.refreshRoot == "/vol/content/patch/" && g.refreshLen == 1);
	CHECK(g.R32(t.ctx + HR::A::CTX_DEVPATH_LEN) == 0 && g.locks == 1 && g.unlocks == 1 && g.depth == 0);
	std::string root;
	CHECK(HR::ReadFixedString(g, t.ctx + HR::A::CTX_ROOT_STR, root) && root == "/vol/content/patch/");   // kept (the new nodes read through it)
	g.m[t.ctx + HR::A::CTX_IDLE - FakeGuest::BASE] = 0;
	dr = HR::DevRefresh(g, t.ctx, 0x778, 0x04B80698, 0x04B80A68, nullptr);
	CHECK(!dr.ran && g.refreshCalls == 1 && dr.why.find("idle") != std::string::npos);
	g.m[t.ctx + HR::A::CTX_IDLE - FakeGuest::BASE] = 1;
	g.W32(t.ctx + HR::A::CTX_DEVPATH_LEN, 5);
	dr = HR::DevRefresh(g, t.ctx, 0x778, 0x04B80698, 0x04B80A68, nullptr);
	CHECK(!dr.ran && g.refreshCalls == 1);             // a dev host path set: not a retail state
	g.W32(t.ctx + HR::A::CTX_DEVPATH_LEN, 0);
	g.refreshTs = 0;                                   // the game didn't take it
	dr = HR::DevRefresh(g, t.ctx, 0x779, 0x04B80698, 0x04B80A68, nullptr);
	CHECK(!dr.ran && g.refreshCalls == 2 && !dr.why.empty());
	CHECK(HR::CountFlag(g, t.ctx, 8) == 4);           // the loaded files
}

// ---- patch 0245: the hot reload folder ----
static uint32_t RdLe32(const HR::Bytes& b, size_t at) { return (uint32_t)b[at] | (uint32_t)b[at + 1] << 8 | (uint32_t)b[at + 2] << 16 | (uint32_t)b[at + 3] << 24; }
static HR::Bytes Body(const HR::Bytes& raw)
{
	HR::Bytes f(RdLe32(raw, 0x1C));
	uLongf n = (uLongf)f.size();
	uncompress(f.data(), &n, raw.data() + 0x80, RdLe32(raw, 0x18));
	return f;
}
// every entry's parent before it, and everything between them below the parent (the game's depth-first walk, 0x032DEAA4)
static bool TreeOk(const HR::Table& t)
{
	for (size_t k = 0; k < t.e.size(); k++)
	{
		std::string q = t.e[k].path;
		if (q.back() == '/')
			q.pop_back();
		const size_t s = q.find_last_of('/');
		const std::string par = q.substr(0, s + 1);
		if (par == "data/" && t.prefixed)
			continue;
		auto it = t.idx.find(par);
		if (it == t.idx.end() || it->second >= k)
			return false;
		for (size_t j = it->second + 1; j < k; j++)
			if (t.e[j].path.rfind(par, 0) != 0)
				return false;
	}
	return true;
}
// a packed folder (Sm4shExplorer's layout: the folder's 0x80 bytes, each file at its offset) and loose files, as the game's tables are:
// no "data/" entry
static std::vector<HR::Entry> GameEntries()
{
	constexpr uint32_t L = HR::RF_LOCALISED;
	return { E("data/fighter/", 0, 0, 0, F), E("data/fighter/mario/", 0, 0, 0, F | P), E("data/fighter/mario/model/", 0x80, 0, 0, F),
		E("data/fighter/mario/model/a.nud", 0x100, 0x200, 0x200, 0), E("data/fighter/mario/model/b.nut", 0x300, 0x100, 0x400, 0),
		E("data/fighter/mario/model/c.vbn", 0x800, 0x80, 0x80, 0), E("data/fighter/kirby/", 0, 0, 0, F),
		E("data/fighter/kirby/script/", 0, 0, 0, F), E("data/fighter/kirby/script/animcmd/", 0, 0, 0, F),
		E("data/fighter/kirby/script/animcmd/body/", 0, 0, 0, F), E("data/fighter/kirby/script/animcmd/body/game.bin", 0, 64, 64, P),
		E("data/fighter/kirby/script/animcmd/body/effect.bin", 0, 32, 32, P), E("data/ui/", 0, 0, 0, F), E("data/ui/message/", 0, 0, 0, F),
		E("data/ui/message/menu.msbt", 0, 48, 48, P | L) };
}

static void TestGameTable(const fs::path& out)
{
	// many names: the names cross 0x2000 several times; one stem with two extensions (shared)
	std::vector<HR::Entry> en = GameEntries();
	en.push_back(E("data/many/", 0, 0, 0, F));
	for (int k = 0; k < 1500; k++)
		en.push_back(E("data/many/file_number_" + std::to_string(k) + ".bin", 0, 4, 4, P));
	en.push_back(E("data/many/file_number_7.nut", 0, 4, 4, P));
	const HR::Bytes raw = HR::BuildGameTable(en, 0, true);
	HR::Table t = Parse(raw);
	CHECK(t.prefixed && t.e.size() == en.size());
	bool same = t.e.size() == en.size();
	for (size_t k = 0; same && k < en.size(); k++)
		same = t.e[k].path == en[k].path && t.e[k].off == en[k].off && t.e[k].cmp == en[k].cmp && t.e[k].dec == en[k].dec &&
			(t.e[k].flags & ~0xFFu) == en[k].flags;
	CHECK(same);
	CHECK(TreeOk(t));
	// the header and body as Sm4shExplorer's RFManager writes them
	const HR::Bytes f = Body(raw);
	const uint32_t ress = RdLe32(raw, 0x10), namesOff = RdLe32(raw, 0x20), namesSize = RdLe32(raw, 0x24);
	CHECK(raw[0] == 'R' && raw[1] == 'F' && raw[2] == 6 && RdLe32(raw, 4) == 0x80 && RdLe32(raw, 0xC) == 0x80);
	CHECK(RdLe32(raw, 0x28) == en.size() + 1 && ress == 0x18 + 24 * en.size() && raw[0x2C] == 0xAA && raw[0x7F] == 0xAA);
	CHECK(RdLe32(f, 4) == 0x10 && RdLe32(f, 0x14) == 0x200 && RdLe32(f, 0) == 0 && RdLe32(f, 8) == 0);   // the unnamed root
	CHECK((namesOff - 0x80) % 0x10 == 0 && namesOff - 0x80 >= ress + 0x20 && f[ress] == 0xBB);
	CHECK(f.size() % 0x10 == 0 && f.size() >= namesOff - 0x80 + namesSize + 0x60 && f.back() == 0xBB);
	// the names as the game reads them: chunk (w >> 13) & 0x3FF, offset w & 0x1FFF; none across a chunk; the depth below data/
	const size_t names = namesOff - 0x80;
	const uint32_t chunks = f[names];
	CHECK(chunks >= 2 && namesSize == 4 + chunks * 0x2000 + 4 + 4 * 70);
	bool inChunk = true, depthOk = true, rootName = f[names + 4 + 0x10] == 0;
	std::set<uint32_t> stemOffs;
	for (size_t k = 0; k < en.size(); k++)
	{
		const uint32_t w = RdLe32(f, 0x18 + 24 * k + 4), fl = RdLe32(f, 0x18 + 24 * k + 20);
		const uint32_t chunk = (w >> 13) & 0x3FF, off = w & 0x1FFF;
		const size_t at = names + 4 + chunk * 0x2000 + off;
		size_t len = 0;
		while (f[at + len])
			len++;
		inChunk = inChunk && (off + len) < 0x2000 && chunk < chunks;
		const std::string tp = en[k].path.substr(5);
		uint32_t d = 0;
		for (size_t j = 0; j + 1 < tp.size(); j++)
			d += tp[j] == '/';
		depthOk = depthOk && (fl & 0xFF) == d + 1;
		if (en[k].path == "data/many/file_number_7.bin" || en[k].path == "data/many/file_number_7.nut")
			stemOffs.insert(w & 0xFFFFFF);
	}
	CHECK(inChunk && depthOk && rootName);
	CHECK(stemOffs.size() == 1);                       // shared
	// the extension table after the chunks: 70 entries, .bin's and .nud's point at their strings, an unused one 0
	const size_t xt = names + 4 + chunks * 0x2000;
	CHECK(RdLe32(f, xt) == 70);
	auto extAt = [&](int k) { return std::string((const char*)&f[names + 4 + RdLe32(f, xt + 4 + 4 * k)]); };
	CHECK(extAt(1) == ".bin" && extAt(7) == ".nud" && extAt(3) == ".nut" && RdLe32(f, xt + 4 + 4 * 0x15) == 0);
	CHECK(HR::ExtIndex("a.bin") == 1 && HR::ExtIndex("a.HKX") == 40 && HR::ExtIndex("noext") == 0 && HR::ExtIndex("a.zzz") == -1);
	// files for the Python check (tools/rf_check.py's reader on them)
	std::ofstream(out / "resource(us_en)", std::ios::binary).write((const char*)raw.data(), (std::streamsize)raw.size());
	// the patchlist
	HR::PatchList pl;
	pl.header.assign(0x80, 0x5A);
	pl.paths = { "data/animcmd/packed", "data/fighter/mario/packed" };
	const HR::Bytes plr = HR::BuildPatchList(pl);
	HR::PatchList back;
	std::string why;
	CHECK(plr.size() == 0x80 * 3 && RdLe32(plr, 4) == 2 && plr[0] == 0x5A && HR::ParsePatchList(plr, back, why) && back.paths == pl.paths);
	CHECK(!HR::ParsePatchList(HR::Bytes(plr.begin(), plr.begin() + 0x100), back, why));
}

static void TestDropPaths()
{
	CHECK(HR::DropPathOf("fighter/gyro/script/animcmd/body/game.bin") == "data/fighter/gyro/script/animcmd/body/game.bin");
	CHECK(HR::DropPathOf("data/fighter/x.bin") == "data/fighter/x.bin");
	CHECK(HR::DropPathOf("data(us_en)/ui/message/menu.msbt") == "data(us_en)/ui/message/menu.msbt");
	CHECK(HR::DropPathOf("content/patch/data/effect/a.eff") == "data/effect/a.eff");
	CHECK(HR::DropPathOf("fighter\\gyro\\a.bin") == "data/fighter/gyro/a.bin");
	CHECK(HR::DropPathOf("resource(us_en)").empty() && HR::DropPathOf("readme.txt").empty());
	CHECK(HR::DropPathOf("fighter/gyro/desktop.ini").empty() && HR::DropPathOf("fighter/.DS_Store").empty() &&
		HR::DropPathOf("fighter/.git/config").empty() && HR::DropPathOf("__MACOSX/fighter/a.bin").empty() &&
		HR::DropPathOf("fighter/Thumbs.db").empty() && HR::DropPathOf("fighter/a.bin~").empty());
	std::string r;
	CHECK(HR::TableKey("data(us_en)/ui/a.msbt", &r) == "data/ui/a.msbt" && r == "(us_en)");
	CHECK(HR::TableKey("data/ui/a.msbt", &r) == "data/ui/a.msbt" && r.empty());
	// a zlib file inflated; a plain one as it is
	HR::Bytes plain(5000, 3), z(compressBound(5000)), outb;
	uLongf zn = (uLongf)z.size();
	compress2(z.data(), &zn, plain.data(), 5000, 6);
	z.resize(zn);
	CHECK(HR::DropBytes(z, outb) && outb == plain);
	CHECK(!HR::DropBytes(plain, outb) && outb == plain);
}

static const HR::DropEntry* DE(const HR::Overlay& ov, const std::string& p)
{
	auto it = ov.files.find(p);
	return it == ov.files.end() ? nullptr : &it->second;
}

static void TestMergeDrop()
{
	const HR::Table base = Parse(HR::BuildGameTable(GameEntries(), 0, true));
	CHECK(base.prefixed && base.Find("data/fighter/mario/model/a.nud") && base.Find("data/fighter/kirby/script/animcmd/body/game.bin")->Loose());
	const std::set<std::string> listed = { "data/fighter/kirby/script/animcmd/body/effect.bin" };
	const std::map<std::string, uint64_t> drop = {
		{ "data/fighter/kirby/script/animcmd/body/game.bin", 100 },        // a loose file, longer
		{ "data/fighter/kirby/script/animcmd/body/effect.bin", 20 },       // a loose file the modpack has, shorter
		{ "data/fighter/mario/model/a.nud", 0x100 },                        // in the packed folder, shorter than its copy
		{ "data/fighter/mario/model/b.nut", 0x50 },                         // ... compressed in the package (0x100 -> 0x400)
		{ "data/fighter/mario/model/c.vbn", 0x100 },                        // ... the last, longer: past the package's end
		{ "data/fighter/kirby/script/animcmd/body/new.bin", 12 },           // new, its folder exists
		{ "data/fighter/newguy/x/y.bin", 16 },                              // new, two new folders
		{ "data/fighter/mario/model/d.nud", 0x40 },                         // new in the packed folder
		{ "data/fighter/mario/model/sub/e.nud", 0x40 },                     // a new folder in the packed folder
		{ "data/ui/message/menu.msbt", 50 },                                // localised, put under data/
		{ "data(us_en)/ui/message/menu.msbt", 52 },                         // ... its region's
		{ "data(fr_fr)/ui/message/menu.msbt", 52 },                         // another region's: not this table's
		{ "data/fighter/kirby/x.zzz", 4 },                                  // an extension the table hasn't
		{ "data/fighter/mario/packed", 64 },                                // a package file
		{ "data/fighter/kirby/script/animcmd/body/zero.bin", 0 },
	};
	const HR::Overlay ov = HR::MergeDrop(base, listed, drop, "(us_en)");
	const HR::Table& t = ov.table;
	using K = HR::DropKind;
	auto kind = [&](const std::string& p) { const HR::DropEntry* d = DE(ov, p); return d ? d->kind : (K)99; };
	CHECK(kind("data/fighter/kirby/script/animcmd/body/game.bin") == K::Loose);
	const HR::Entry* g = t.Find("data/fighter/kirby/script/animcmd/body/game.bin");
	CHECK(g && g->off == 0 && g->cmp == 100 && g->dec == 100 && g->flags == base.Find(g->path)->flags);
	CHECK(DE(ov, g->path)->nodeSet == HR::NODE_PATCH && !DE(ov, g->path)->listedBefore);
	CHECK(t.Find("data/fighter/kirby/script/animcmd/body/effect.bin")->cmp == 20 && DE(ov, "data/fighter/kirby/script/animcmd/body/effect.bin")->listedBefore);
	// in the packed folder: the node read on its own (0x4000), never shorter than its packed copy (cmp and dec), the files around it unchanged
	CHECK(kind("data/fighter/mario/model/a.nud") == K::InPack);
	const HR::Entry* a = t.Find("data/fighter/mario/model/a.nud");
	CHECK(a->off == 0x100 && a->cmp == 0x200 && a->dec == 0x200 && (a->flags & HR::RF_OVERRIDE) && DE(ov, a->path)->served == 0x200);
	CHECK(DE(ov, a->path)->nodeSet == (HR::NODE_OVERRIDE | HR::NODE_PATCH) && DE(ov, a->path)->package == "data/fighter/mario/");
	const HR::Entry* b = t.Find("data/fighter/mario/model/b.nut");
	CHECK(kind(b->path) == K::InPack && b->cmp == 0x400 && b->dec == 0x400 && b->off == 0x300);
	CHECK(kind("data/fighter/mario/model/c.vbn") == K::Refused);
	const HR::Entry* c = t.Find("data/fighter/mario/model/c.vbn");
	const HR::Entry* c0 = base.Find("data/fighter/mario/model/c.vbn");
	CHECK(c->off == c0->off && c->cmp == c0->cmp && c->dec == c0->dec && c->flags == c0->flags);
	const HR::Entry* pk = t.Find("data/fighter/mario/");
	const HR::Entry* md = t.Find("data/fighter/mario/model/");
	CHECK(pk->off == 0 && pk->flags == base.Find("data/fighter/mario/")->flags && md->off == 0x80 && md->flags == base.Find(md->path)->flags);
	// new files: in the tree, their folders made; in the packed folder right after its folder at the folder's offset
	CHECK(kind("data/fighter/kirby/script/animcmd/body/new.bin") == K::New && kind("data/fighter/newguy/x/y.bin") == K::New);
	const HR::Entry* nw = t.Find("data/fighter/kirby/script/animcmd/body/new.bin");
	CHECK(nw && nw->off == 0 && nw->cmp == 12 && (nw->flags & HR::RF_PACKAGE) && (nw->flags & 0xFF) == 6);
	CHECK(t.Find("data/fighter/newguy/") && t.Find("data/fighter/newguy/x/") && (t.Find("data/fighter/newguy/x/")->flags & HR::RF_FOLDER));
	CHECK(kind("data/fighter/mario/model/d.nud") == K::NewInPack);
	const HR::Entry* dn = t.Find("data/fighter/mario/model/d.nud");
	CHECK(dn && dn->off == 0x80 && dn->cmp == 0x40 && (dn->flags & HR::RF_OVERRIDE) && t.idx.at(dn->path) == t.idx.at("data/fighter/mario/model/") + 1);
	CHECK(kind("data/fighter/mario/model/sub/e.nud") == K::Refused && !t.Find("data/fighter/mario/model/sub/"));
	// regions
	CHECK(kind("data/ui/message/menu.msbt") == K::Refused && kind("data(us_en)/ui/message/menu.msbt") == K::Loose);
	CHECK(DE(ov, "data(us_en)/ui/message/menu.msbt")->nodeSet == HR::NODE_PATCH_REGION && t.Find("data/ui/message/menu.msbt")->cmp == 52);
	CHECK(!DE(ov, "data(fr_fr)/ui/message/menu.msbt"));
	CHECK(kind("data/fighter/kirby/x.zzz") == K::Refused && kind("data/fighter/mario/packed") == K::Refused &&
		kind("data/fighter/kirby/script/animcmd/body/zero.bin") == K::Refused);
	// the table: the running game's order kept, depth-first, the patchlist's new paths; a round trip
	std::string why;
	CHECK(HR::OrderKept(base, t, why) && TreeOk(t));
	const std::vector<std::string> wantAdd = { "data/fighter/kirby/script/animcmd/body/game.bin", "data/fighter/kirby/script/animcmd/body/new.bin",
		"data/fighter/mario/model/a.nud", "data/fighter/mario/model/b.nut", "data/fighter/mario/model/d.nud", "data/fighter/newguy/x/y.bin",
		"data(us_en)/ui/message/menu.msbt" };
	std::set<std::string> got(ov.patchAdd.begin(), ov.patchAdd.end());
	CHECK(got == std::set<std::string>(wantAdd.begin(), wantAdd.end()));
	const HR::Table rt = Parse(HR::BuildGameTable(t.e, t.ts, t.prefixed));
	bool same = rt.e.size() == t.e.size();
	for (size_t k = 0; same && k < t.e.size(); k++)
		same = rt.e[k].path == t.e[k].path && rt.e[k].off == t.e[k].off && rt.e[k].cmp == t.e[k].cmp && (rt.e[k].flags & ~0xFFu) == (t.e[k].flags & ~0xFFu);
	CHECK(same);
	// the guards of a packed folder: too big to be read on its own; the last file of a package bigger than a span
	{
		std::vector<HR::Entry> big = GameEntries();
		big[5].cmp = big[5].dec = 0x70000;           // c.vbn (the last): the package's slot > 0x80000 with the rest
		big[3].dec = 0x10000;
		const HR::Table bt = Parse(HR::BuildGameTable(big, 0, true));
		const HR::Overlay bo = HR::MergeDrop(bt, {}, { { "data/fighter/mario/model/c.vbn", 0x10 }, { "data/fighter/mario/model/a.nud", 0x7D000 } }, "");
		CHECK(DE(bo, "data/fighter/mario/model/c.vbn")->kind == K::Refused && DE(bo, "data/fighter/mario/model/c.vbn")->why.find("last file") != std::string::npos);
		CHECK(DE(bo, "data/fighter/mario/model/a.nud")->kind == K::Refused && DE(bo, "data/fighter/mario/model/a.nud")->why.find("too big") != std::string::npos);
	}
	// deleted from the folder: the modpack's again (listed: its patch flag kept), a packed one's override flag cleared; a file only the
	// folder had isn't the merge's (the caller keeps it)
	const std::set<std::string> prev = { "data/fighter/kirby/script/animcmd/body/game.bin", "data/fighter/kirby/script/animcmd/body/effect.bin",
		"data/fighter/mario/model/a.nud", "data/fighter/newguy/x/y.bin" };
	const HR::Overlay ov2 = HR::MergeDrop(base, listed, {}, "(us_en)", nullptr, &prev);
	CHECK(kind("data/fighter/kirby/script/animcmd/body/game.bin") == K::Loose);
	const HR::DropEntry* rg = DE(ov2, "data/fighter/kirby/script/animcmd/body/game.bin");
	const HR::DropEntry* re = DE(ov2, "data/fighter/kirby/script/animcmd/body/effect.bin");
	const HR::DropEntry* ra = DE(ov2, "data/fighter/mario/model/a.nud");
	CHECK(rg && rg->kind == K::Restore && rg->nodeClear == (HR::NODE_PATCH | HR::NODE_OVERRIDE) && rg->after.cmp == 64);
	CHECK(re && re->kind == K::Restore && re->nodeClear == HR::NODE_OVERRIDE);
	CHECK(ra && ra->kind == K::Restore && ra->nodeClear == (HR::NODE_PATCH | HR::NODE_OVERRIDE) && ra->package == "data/fighter/mario/");
	CHECK(!DE(ov2, "data/fighter/newguy/x/y.bin") && ov2.table.e.size() == base.e.size() && ov2.patchAdd.empty());
	CHECK(ov.Count(K::Refused) == 6 && ov.Line().find("6 refused") != std::string::npos);
}

static void TestDropPlan(const fs::path& out)
{
	const HR::Table base = Parse(HR::BuildGameTable(GameEntries(), 0, true));
	const std::string gp = "data/fighter/kirby/script/animcmd/body/game.bin", an = "data/fighter/mario/model/a.nud",
		nn = "data/fighter/kirby/script/animcmd/body/new.bin", dn = "data/fighter/mario/model/d.nud";
	// the running game: game.bin from the folder (100 bytes); now 120 bytes, a.nud added, new.bin and d.nud new
	const HR::Overlay ov1 = HR::MergeDrop(base, {}, { { gp, 100 } }, "");
	const HR::Overlay ov2 = HR::MergeDrop(base, {}, { { gp, 120 }, { an, 0x80 }, { nn, 12 }, { dn, 8 } }, "");
	const fs::path kept = out / "kept";
	fs::create_directories(kept);
	auto copy = [&](const std::string& p, const HR::DropEntry& d, uint8_t fill) {
		HR::Bytes b(d.served, 0);
		std::fill(b.begin(), b.begin() + (long)d.size, fill);
		const fs::path f = kept / fs::path(p).filename();
		std::ofstream(f, std::ios::binary).write((const char*)b.data(), (std::streamsize)b.size());
		HR::DiskFile df;
		df.host = f, df.size = b.size(), df.priority = 0x7FFFFFFF, df.redirect = true, df.drop = true;
		return df;
	};
	std::map<std::string, HR::DropEntry> dm;
	for (auto [p, d] : ov2.files)
	{
		d.disk = copy(p, d, 9);
		dm[d.key] = d;
	}
	const HR::ReadFn rd = [](const HR::DiskFile& f, HR::Bytes& b, std::string& why) {
		std::ifstream in(f.host, std::ios::binary);
		if (!in)
			return why = "no file", false;
		b.assign(std::istreambuf_iterator<char>(in), {});
		return true;
	};
	const std::set<std::string> changed = { HR::DROP_KEY + gp, HR::DROP_KEY + an, HR::DROP_KEY + nn, HR::DROP_KEY + dn };
	HR::Plan plan = HR::MakePlan(ov1.table, &ov2.table, {}, changed, rd, true, &dm);
	auto item = [&](const std::string& p) -> const HR::Item* {
		for (const HR::Item& i : plan.items)
			if (i.path == p)
				return &i;
		return nullptr;
	};
	CHECK(!plan.fatal && plan.refused.empty() && plan.items.size() == 4);
	const HR::Item* ig = item(gp);
	CHECK(ig && ig->fromDrop && ig->when == HR::When::Reset && ig->data.size() == 120 && ig->data[0] == 9 && ig->sizeChanged &&
		ig->redirectHost == dm[gp].disk.host && ig->vpath == gp && ig->nodeSet == HR::NODE_PATCH && !ig->inPack);
	const HR::Item* ia = item(an);
	CHECK(ia && ia->inPack && ia->package == "data/fighter/mario/" && ia->data.size() == 0x200 && ia->data[0x7F] == 9 && ia->data[0x80] == 0 &&
		ia->when == HR_HELD && ia->nodeSet == (HR::NODE_OVERRIDE | HR::NODE_PATCH));
	const HR::Item* in = item(nn);
	CHECK(in && in->isNew && in->when == HR::When::NextLoad);
	const HR::Item* id = item(dn);
	CHECK(id && id->isNew && id->when == HR::When::Restart && id->why.find("next Cemu start") != std::string::npos);
	// applied: the next batch with nothing changed has nothing to do
	{
		HR::Table live = ov1.table;
		std::set<std::string> ap;
		for (const HR::Item& i : plan.items)
			if (i.when != HR::When::Restart)
				ap.insert(i.path);
		HR::ApplyToLive(live, plan, ap);
		std::map<std::string, HR::DropEntry> dm2 = dm;
		dm2.erase(dn);
		const HR::Overlay ov3 = HR::MergeDrop(base, {}, { { gp, 120 }, { an, 0x80 }, { nn, 12 } }, "");
		const HR::Plan p2 = HR::MakePlan(live, &ov3.table, {}, {}, rd, true, &dm2);
		CHECK(p2.items.empty() && p2.refused.empty() && !p2.fatal);
	}
	// deleted from the folder: game.bin the game's own again (no redirect, its patch flag cleared, no bytes: sizes only), a.nud the package's
	const std::set<std::string> prev = { gp, an };
	const HR::Overlay ov4 = HR::MergeDrop(base, {}, {}, "", nullptr, &prev);
	std::map<std::string, HR::DropEntry> dm4;
	for (auto [p, d] : ov4.files)
		dm4[d.key] = d;
	// (a file only the folder had stays, a ghost: the thread keeps it in the merge, so the running game still finds it)
	const HR::Table live = HR::MergeDrop(base, {}, { { gp, 120 }, { an, 0x80 } }, "").table;
	const HR::Plan p4 = HR::MakePlan(live, &ov4.table, {}, { HR::DROP_KEY + gp, HR::DROP_KEY + an }, rd, true, &dm4);
	CHECK(!p4.fatal && p4.items.size() == 2);
	CHECK(HR::MakePlan(ov2.table, &ov4.table, {}, {}, rd, true, &dm4).fatal);   // ... else: a file the game knows gone: nothing applied
	const HR::Item* rg = nullptr;
	const HR::Item* ra = nullptr;
	for (const HR::Item& i : p4.items)
		(i.path == gp ? rg : ra) = &i;
	CHECK(rg && rg->redirectRemove && rg->noData && rg->now.cmp == 64 && rg->nodeClear == (HR::NODE_PATCH | HR::NODE_OVERRIDE) && rg->when == HR_HELD);
	CHECK(ra && ra->redirectRemove && ra->noData && ra->inPack && ra->now.cmp == 0x200 && ra->now.off == 0x100 && !(ra->now.flags & HR::RF_OVERRIDE));
	// a refused file: reported when it changed, not at every batch
	std::map<std::string, HR::DropEntry> dm5;
	HR::DropEntry bad;
	bad.path = bad.key = "data/fighter/kirby/x.zzz";
	bad.why = "no";
	dm5[bad.key] = bad;
	CHECK(HR::MakePlan(base, nullptr, {}, { HR::DROP_KEY + bad.path }, rd, true, &dm5).refused.size() == 1);
	CHECK(HR::MakePlan(base, nullptr, {}, {}, rd, true, &dm5).refused.empty());
}

static void TestBootOverlay(const fs::path& out)
{
	HR::BootInput in;
	in.tables["resource(us_en)"] = HR::BuildGameTable(GameEntries(), 0, true);
	HR::PatchList pl;
	pl.header.assign(0x80, 0);
	pl.header[0] = 1, pl.header[2] = 'P', pl.header[3] = 'L';
	pl.paths = { "data/fighter/kirby/script/animcmd/body/effect.bin" };
	in.patchlist = HR::BuildPatchList(pl);
	in.drop["data/fighter/kirby/script/animcmd/body/game.bin"] = HR::Bytes(100, 1);
	in.drop["data/fighter/mario/model/a.nud"] = HR::Bytes(0x10, 2);
	in.drop["data/fighter/newguy/x/y.bin"] = HR::Bytes(16, 3);
	in.drop["data(fr_fr)/ui/message/menu.msbt"] = HR::Bytes(8, 4);
	in.drop["data/fighter/kirby/x.zzz"] = HR::Bytes(8, 4);
	HR::BootOverlay bo;
	std::string why;
	CHECK(HR::BuildBootOverlay(in, bo, why));
	CHECK(bo.tables.size() == 1 && bo.Used() == 3 && bo.Refused() == 2 && bo.served["data/fighter/mario/model/a.nud"] == 0x200);
	const HR::Table t = Parse(bo.tables["resource(us_en)"]);
	CHECK(t.prefixed && t.Find("data/fighter/newguy/x/y.bin") && t.Find("data/fighter/kirby/script/animcmd/body/game.bin")->cmp == 100 &&
		(t.Find("data/fighter/mario/model/a.nud")->flags & HR::RF_OVERRIDE) && TreeOk(t));
	HR::PatchList back;
	CHECK(HR::ParsePatchList(bo.patchlist, back, why) && back.paths.size() == 4 && back.paths[0] == pl.paths[0] && back.header[2] == 'P');
	CHECK(bo.files["data(fr_fr)/ui/message/menu.msbt"].why.find("region") != std::string::npos);
	std::ofstream(out / "patchlist", std::ios::binary).write((const char*)bo.patchlist.data(), (std::streamsize)bo.patchlist.size());
	std::ofstream(out / "resource(us_en).modpack", std::ios::binary).write((const char*)in.tables["resource(us_en)"].data(),
		(std::streamsize)in.tables["resource(us_en)"].size());
	std::ofstream(out / "resource(us_en).overlay", std::ios::binary).write((const char*)bo.tables["resource(us_en)"].data(),
		(std::streamsize)bo.tables["resource(us_en)"].size());
	// nothing in the folder the game takes: no table given in place of the modpack's
	HR::BootInput in2 = in;
	in2.drop.clear();
	in2.drop["data/fighter/kirby/x.zzz"] = HR::Bytes(8, 4);
	CHECK(HR::BuildBootOverlay(in2, bo, why) && bo.tables.empty() && bo.patchlist.empty() && bo.Used() == 0);
	// two tables: a packed folder's file served at the longest copy either needs
	HR::BootInput in3 = in;
	std::vector<HR::Entry> other = GameEntries();
	other[3].cmp = other[3].dec = 0x280;              // (a table that disagrees: the copy is the longer)
	other[4].off = 0x380;
	other[5].off = 0x880;
	in3.tables["resource"] = HR::BuildGameTable(other, 0, true);
	CHECK(HR::BuildBootOverlay(in3, bo, why) && bo.served["data/fighter/mario/model/a.nud"] == 0x280 &&
		Parse(bo.tables["resource(us_en)"]).Find("data/fighter/mario/model/a.nud")->cmp == 0x280);
}

// 0253: a fighter's ACMD files in the hot reload folder with the modpack's tables as Sm4shExplorer writes them (the user's log: Toon Link's
// five animcmd/body files, every one "refused (refused by another of the game's tables)"). The fighter's script/ folder is packed (its
// `packed` file in the modpack, on its patchlist); the entries' flags are Sm4shExplorer's (CalculateFlags): 0x800 on every entry of the
// region-less `resource`, in `resource(us_en)` / `(us_fr)` / `(us_sp)` only on what the region's partition has (us_fr / us_sp 8 more
// entries); a folder in a package 0x1000. 0245 read 0x800 as "localised" in the region-less table too: every data/ file refused there,
// then (the tables agree) in every table, and the reason lost by the next pass.
static std::vector<HR::Entry> ToonEntries(bool regionLess, bool packLocalised, int extra)
{
	const uint32_t L = HR::RF_LOCALISED, Q = HR::RF_PACKED_FOLDER;
	const uint32_t all = regionLess ? L : 0, pk = regionLess || packLocalised ? L : 0;
	std::vector<HR::Entry> v = { E("data/fighter/", 0, 0, 0, F | all), E("data/fighter/toonlink/", 0, 0, 0, F | all),
		E("data/fighter/toonlink/script/", 0, 150000, 480000, F | P | Q | all),
		E("data/fighter/toonlink/script/ai/", 0x80, 8000, 40000, F | Q | pk),
		E("data/fighter/toonlink/script/ai/attack_data.bin", 0x100, 700, 1700, pk),
		E("data/fighter/toonlink/script/ai/script.bin", 0x400, 3700, 17000, pk),
		E("data/fighter/toonlink/script/animcmd/", 0x1200, 33000, 100000, F | Q | pk),
		E("data/fighter/toonlink/script/animcmd/body/", 0x1280, 21000, 88000, F | Q | pk),
		E("data/fighter/toonlink/script/animcmd/body/effect.bin", 0x1300, 3800, 25000, pk),
		E("data/fighter/toonlink/script/animcmd/body/expression.bin", 0x2200, 4600, 18000, pk),
		E("data/fighter/toonlink/script/animcmd/body/game.bin", 0x3400, 6400, 31000, pk),
		E("data/fighter/toonlink/script/animcmd/body/motion.mtable", 0x4E00, 2400, 2400, pk),
		E("data/fighter/toonlink/script/animcmd/body/sound.bin", 0x5800, 3400, 10400, pk),
		E("data/fighter/toonlink/script/animcmd/weapon/", 0x6580, 0, 0, F | Q | pk),
		E("data/fighter/toonlink/script/animcmd/weapon/bow/", 0x6600, 0, 0, F | Q | pk),
		E("data/fighter/toonlink/script/animcmd/weapon/bow/game.bin", 0x6680, 16, 16, pk),
		E("data/fighter/toonlink/script/msc/", 0x6700, 0, 0, F | Q | pk),
		E("data/fighter/toonlink/script/msc/toonlink.mscsb", 0x6780, 109000, 320000, pk),
		E("data/ui/", 0, 0, 0, F | all), E("data/ui/message/", 0, 0, 0, F | all), E("data/ui/message/menu.msbt", 0, 48, 48, P | L) };
	for (int k = 0; k < extra; k++)
		v.push_back(E("data/ui/message/region_only_" + std::to_string(k) + ".msbt", 0, 16, 16, P | L));
	return v;
}

static HR::BootInput ToonInput(bool packLocalised)
{
	HR::BootInput in;
	in.tables["resource"] = HR::BuildGameTable(ToonEntries(true, false, 0), 0, true);
	in.tables["resource(us_en)"] = HR::BuildGameTable(ToonEntries(false, packLocalised, 0), 0, true);
	in.tables["resource(us_fr)"] = HR::BuildGameTable(ToonEntries(false, packLocalised, 8), 0, true);
	in.tables["resource(us_sp)"] = HR::BuildGameTable(ToonEntries(false, packLocalised, 8), 0, true);
	HR::PatchList pl;
	pl.header.assign(0x80, 0);
	pl.header[0] = 1, pl.header[2] = 'P', pl.header[3] = 'L';
	pl.paths = { "data/fighter/dedede/script/packed", "data/fighter/toonlink/script/packed" };
	in.patchlist = HR::BuildPatchList(pl);
	const std::string b = "data/fighter/toonlink/script/animcmd/body/";
	in.drop[b + "effect.bin"] = HR::Bytes(26000, 1);       // the user's edits (longer and shorter than the packed copies' dec)
	in.drop[b + "expression.bin"] = HR::Bytes(18064, 2);
	in.drop[b + "game.bin"] = HR::Bytes(33000, 3);
	in.drop[b + "motion.mtable"] = HR::Bytes(2424, 4);
	in.drop[b + "sound.bin"] = HR::Bytes(10444, 5);
	return in;
}

static void TestUserTables0253()
{
	const std::string b = "data/fighter/toonlink/script/animcmd/body/";
	const std::vector<std::pair<std::string, uint32_t>> want = { { "effect.bin", 26000 }, { "expression.bin", 18064 }, { "game.bin", 33000 },
		{ "motion.mtable", 2424 }, { "sound.bin", 10444 } };
	for (int nintendo = 0; nintendo < 2; nintendo++)
	{
		// Sm4shExplorer's regional flags; then 0x800 on the packed folder's files in the regional tables too (Nintendo's, as Sm4shExplorer's
		// notes have them): unmarked in the merged tables so the game reads data/ (0x032D58C0 builds data(us_en)/ for a node with 0x400)
		HR::BootInput in = ToonInput(nintendo != 0);
		HR::BootOverlay bo;
		std::string why;
		CHECK(HR::BuildBootOverlay(in, bo, why));
		CHECK(bo.Used() == 5 && bo.Refused() == 0);
		for (const std::string& n : bo.notes)
			CHECK(n.find("refused") == std::string::npos);
		CHECK(bo.tables.size() == 4);
		for (auto& [p, sz] : want)
		{
			const HR::DropEntry& d = bo.files[b + p];
			CHECK(d.kind == HR::DropKind::InPack && d.package == "data/fighter/toonlink/script/" && bo.served[b + p] == sz);
			for (auto& [name, raw] : bo.tables)
			{
				const HR::Table t = Parse(raw);
				const HR::Entry* e = t.Find(b + p);
				const HR::Table mt = Parse(in.tables[name]);
				const HR::Entry* m = mt.Find(b + p);
				CHECK(e && m && e->off == m->off && e->cmp == sz && e->dec == sz && (e->flags & HR::RF_OVERRIDE));
				// the region-less table keeps its 0x800 (no region to read); a regional table's is cleared for the folder's file
				CHECK(((e->flags & HR::RF_LOCALISED) != 0) == (name == "resource"));
				CHECK(TreeOk(t));
			}
		}
		HR::PatchList back;
		CHECK(HR::ParsePatchList(bo.patchlist, back, why) && back.paths.size() == 7 &&
			std::find(back.paths.begin(), back.paths.end(), b + "game.bin") != back.paths.end());
		// the running game (its region's table): the same, and deleted from the folder the entry is localised again
		const HR::Table us = Parse(in.tables["resource(us_en)"]);
		std::map<std::string, uint64_t> sizes;
		for (auto& [p, f] : in.drop)
			sizes[p] = f.size();
		const HR::Overlay ov = HR::MergeDrop(us, bo.listed, sizes, "(us_en)");
		CHECK(ov.Count(HR::DropKind::InPack) == 5 && ov.Count(HR::DropKind::Refused) == 0);
		for (auto& [p, sz] : want)
			CHECK(DE(ov, b + p) && ((DE(ov, b + p)->nodeClear & 0x400) != 0) == (nintendo != 0) &&
				((ov.table.Find(b + p)->flags & HR::RF_LOCALISED) == 0));
		const std::set<std::string> prev = { b + "game.bin" };
		const HR::Overlay gone = HR::MergeDrop(us, bo.listed, {}, "(us_en)", nullptr, &prev);
		CHECK(DE(gone, b + "game.bin") && DE(gone, b + "game.bin")->kind == HR::DropKind::Restore &&
			((DE(gone, b + "game.bin")->nodeSet & 0x400) != 0) == (nintendo != 0));
	}
	// a localised entry given both a data/ and a data(us_en)/ file: the region's copy is the game's (the data/ one refused, saying so)
	{
		const HR::Table us = Parse(HR::BuildGameTable(ToonEntries(false, false, 0), 0, true));
		const HR::Overlay ov = HR::MergeDrop(us, {}, { { "data/ui/message/menu.msbt", 40 }, { "data(us_en)/ui/message/menu.msbt", 44 } }, "(us_en)");
		CHECK(DE(ov, "data(us_en)/ui/message/menu.msbt")->kind == HR::DropKind::Loose && ov.table.Find("data/ui/message/menu.msbt")->cmp == 44 &&
			(ov.table.Find("data/ui/message/menu.msbt")->flags & HR::RF_LOCALISED));
		CHECK(DE(ov, "data/ui/message/menu.msbt")->kind == HR::DropKind::Refused &&
			DE(ov, "data/ui/message/menu.msbt")->why.find("data(us_en)/ copy too") != std::string::npos);
		// a data/ file alone for it: taken, the entry unmarked (the game reads data/ui/message/menu.msbt)
		const HR::Overlay ov2 = HR::MergeDrop(us, {}, { { "data/ui/message/menu.msbt", 40 } }, "(us_en)");
		CHECK(DE(ov2, "data/ui/message/menu.msbt")->kind == HR::DropKind::Loose && !(ov2.table.Find("data/ui/message/menu.msbt")->flags & HR::RF_LOCALISED) &&
			(DE(ov2, "data/ui/message/menu.msbt")->nodeClear & 0x400));
	}
	// a refusal of one table (a data(us_fr)/ copy of a file us_fr doesn't localise): its own reason and the table's name kept through every
	// pass (0245 / 0252 wrote "refused by another of the game's tables" for it: each pass cleared the files and left the refused ones out)
	{
		HR::BootInput in = ToonInput(false);
		const std::string fr = "data(us_fr)/fighter/toonlink/script/animcmd/body/game.bin";
		in.drop[fr] = HR::Bytes(100, 6);
		HR::BootOverlay bo;
		std::string why;
		CHECK(HR::BuildBootOverlay(in, bo, why) && bo.Used() == 5 && bo.Refused() == 1);
		const HR::DropEntry& d = bo.files[fr];
		CHECK(d.kind == HR::DropKind::Refused && d.why.find("not a localised file") != std::string::npos);
		bool named = false;
		for (const std::string& n : bo.notes)
			if (n.rfind(fr + ": ", 0) == 0)
				named = n.find("another of the game's tables") == std::string::npos && n.find("put it under data/") != std::string::npos;
		CHECK(named);
#ifdef SMASH4_HOTRELOAD_0253
		CHECK(d.table == "resource(us_fr)");
		for (const std::string& n : bo.notes)
			if (n.rfind(fr + ": ", 0) == 0)
				CHECK(n == fr + ": refused by resource(us_fr) (not a localised file in resource(us_fr): the game reads it from data/, so put it "
					"under data/)");
		CHECK(bo.RefusedLine() == "game.bin: not a localised file in resource(us_fr): the game reads it from data/, so put it under data/ "
			"(resource(us_fr))");
		HR::BootOverlay none;
		CHECK(HR::BuildBootOverlay(HR::BootInput{ in.tables, in.patchlist, {} }, none, why) && none.RefusedLine().empty());
#endif
	}
#ifdef SMASH4_HOTRELOAD_0253
	// the on-screen line when every file is refused for one reason: the first, how many share it, the table
	{
		HR::BootInput in = ToonInput(false);
		in.drop.clear();
		in.drop["data(us_en)/fighter/toonlink/script/animcmd/body/game.bin"] = HR::Bytes(100, 1);
		in.drop["data(us_en)/fighter/toonlink/script/animcmd/body/sound.bin"] = HR::Bytes(100, 1);
		HR::BootOverlay bo;
		std::string why;
		CHECK(HR::BuildBootOverlay(in, bo, why) && bo.Used() == 0 && bo.Refused() == 2);
		CHECK(bo.RefusedLine() == "game.bin and 1 more: not a localised file in resource(us_en): the game reads it from data/, so put it under "
			"data/ (resource(us_en))");
	}
#endif
}

// the game's unnamed root (its tables have no data/ entry): paths below data/, found and named with it
static void TestUnnamedRoot()
{
	FakeGuest g;
	Tree t(g);
	g.W32(t.nodes["data/"] + 0x18, t.Name(""));
	t.Folder("data/fighter/");
	t.Folder("data/fighter/kirby/");
	const uint32_t f = t.File("data/fighter/kirby/a.bin", 1, 8, 0, 0, 0);
	std::string p;
	CHECK(HR::NodePath(g, t.ctx, f, p) && p == "data/fighter/kirby/a.bin");
	CHECK(HR::FindNode(g, t.ctx, "data/fighter/kirby/a.bin") == f);
	// a packed folder's file: its sizes and flags while not loaded; loaded: left; back: its flags cleared
	t.Folder("data/fighter/mario/");
	const uint32_t pkg = t.nodes["data/fighter/mario/"];
	const uint32_t n = t.File("data/fighter/mario/a.nud", 0, 0x200, 0, 0x100, 0);
	HR::Item it = ItemFor("data/fighter/mario/a.nud", HR::Bytes(0x200, 1));
	it.inPack = true;
	it.package = "data/fighter/mario/";
	it.now.off = 0x100;
	it.nodeSet = HR::NODE_OVERRIDE | HR::NODE_PATCH;
	std::string why;
	g.W16(pkg + 0x10, 0x02);                          // its package being read
	CHECK(HR::RefreshNode(g, t.ctx, n, it, why) == HR::NodeResult::Deferred && g.R16(n + 0x10) == 0x100);
	g.W16(pkg + 0x10, 0);
	CHECK(HR::RefreshNode(g, t.ctx, n, it, why) == HR::NodeResult::Sized && g.R16(n + 0x10) == 0xA100 && g.R32(n + 0x20) == 0x100);
	g.W16(n + 0x10, 0xA108);
	g.W32(n + 0x14, 0x10400000);
	CHECK(HR::RefreshNode(g, t.ctx, n, it, why) == HR::NodeResult::Deferred && g.freedBlocks.empty());
	g.W16(n + 0x10, 0xA100);
	g.W32(n + 0x14, 0);
	HR::Item back = it;
	back.data.clear();
	back.noData = true;
	back.nodeSet = 0;
	back.nodeClear = HR::NODE_OVERRIDE | HR::NODE_PATCH;
	back.now.cmp = back.now.dec = 0x180;
	CHECK(HR::RefreshNode(g, t.ctx, n, back, why) == HR::NodeResult::Sized && g.R16(n + 0x10) == 0x100 && g.R32(n + 0x24) == 0x180);
}

#ifdef SMASH4_HOTRELOAD_0246
// 0246: the hot reload folders: Cemu's user folder's smash4_hotreload, and the one beside Cemu.exe when there (one tree, the user folder's
// file wins a clash); CEMU_SMASH4_HOTRELOAD_DIR alone when set (the others only looked at); a portable Cemu (portable\ or settings.xml
// beside Cemu.exe: the user folder is that one, never counted twice); the rule's line names folders in words only; the hint when the main
// folder is empty but another place has files; the watcher's listing over both
static void TestDropFolders(const fs::path& out)
{
	const fs::path base = out / "drop0246";
	std::error_code ec;
	fs::remove_all(base, ec);
	const fs::path exeDir = base / "Cemu", user = base / "AppData" / "Cemu";
	auto put = [](const fs::path& f, size_t n, char c) {
		fs::create_directories(f.parent_path());
		std::ofstream(f, std::ios::binary) << std::string(n, c);
	};
	fs::create_directories(exeDir);
	fs::create_directories(user);
	const std::string body = "fighter/toonlink/script/animcmd/body/";
	// 1. a normal install: nothing beside Cemu.exe: the user folder's only
	auto f = HR::DropFolders(fs::path(), user, exeDir);
	CHECK(f.size() == 2 && f[0].used && f[0].dir == user / "smash4_hotreload" && f[0].priority == HR::DROP_PRIORITY && !f[0].exists &&
		!f[1].used && f[1].why == "not there");
	CHECK(HR::DropRoots(f).size() == 1 && HR::DropRoots(f)[0].drop && HR::DropRoots(f)[0].redirect && HR::DropRoots(f)[0].label == "hot reload folder");
	CHECK(f[0].name.find("smash4_hotreload in ") == 0 && f[1].name == "smash4_hotreload beside Cemu.exe");
#ifdef _WIN32
	CHECK(f[0].name == "smash4_hotreload in %APPDATA%\\Cemu");
#else
	CHECK(f[0].name == "smash4_hotreload in Cemu's user folder");
#endif
	CHECK(HR::DropHint(f).empty());
	// 2. files beside Cemu.exe only (where the docs said before 0246): read too, the hint names the user folder
	put(exeDir / "smash4_hotreload" / body / "game.bin", 40, 'e');
	put(exeDir / "smash4_hotreload" / body / "effect.bin", 30, 'e');
	put(exeDir / "smash4_hotreload" / "readme.txt", 3, 'x');          // (a file at the top: not the game's)
	fs::create_directories(user / "smash4_hotreload");
	f = HR::DropFolders(fs::path(), user, exeDir);
	CHECK(f.size() == 2 && f[1].used && f[1].exists && f[1].files == 2 && f[1].priority == HR::DROP_PRIORITY - 1 && f[0].exists && f[0].files == 0);
	const std::string hint = HR::DropHint(f);
	CHECK(hint.find("2 file(s) read from smash4_hotreload beside Cemu.exe") == 0 && hint.find("move them there") != std::string::npos);
	const std::string rule = HR::DropRule(f);
	CHECK(rule.find(": used (") != std::string::npos && rule.find("2 file(s)") != std::string::npos && rule.find(base.generic_string()) == std::string::npos);
	// 3. both: one tree, the user folder's copy wins a clash
	put(user / "smash4_hotreload" / body / "game.bin", 50, 'u');
	f = HR::DropFolders(fs::path(), user, exeDir);
	CHECK(f[0].files == 1 && f[1].files == 2 && HR::DropHint(f).empty());
	HR::Listing l;
	std::string why;
	CHECK(HR::ListRoots(HR::DropRoots(f), l, why));
	const std::string key = std::string(HR::DROP_KEY) + "data/" + body;
	CHECK(l.size() == 2 && l.count(key + "game.bin") && l[key + "game.bin"].size == 50 && l[key + "game.bin"].priority == HR::DROP_PRIORITY &&
		l.count(key + "effect.bin") && l[key + "effect.bin"].size == 30 && l[key + "effect.bin"].drop);
	// 4. the user folder emptied: the other's files read; deleted beside Cemu.exe: the user folder's only
	fs::remove(user / "smash4_hotreload" / body / "game.bin");
	CHECK(HR::ListRoots(HR::DropRoots(HR::DropFolders(fs::path(), user, exeDir)), l, why) && l[key + "game.bin"].size == 40);
	// 5. portable: Cemu.exe's portable folder is the user folder: one folder (not two of the same)
	fs::create_directories(exeDir / "portable" / "smash4_hotreload");
	f = HR::DropFolders(fs::path(), exeDir / "portable", exeDir);
	CHECK(f.size() == 2 && f[0].name == "smash4_hotreload in the portable folder beside Cemu.exe" && f[1].used);
	// settings.xml beside Cemu.exe: the user folder is Cemu.exe's own: beside Cemu.exe is the same folder (looked at once)
	f = HR::DropFolders(fs::path(), exeDir, exeDir);
	CHECK(f.size() == 1 && f[0].used && f[0].files == 2 && f[0].name.find("Cemu.exe's folder") != std::string::npos);
	CHECK(HR::SameFolder(exeDir / "smash4_hotreload", exeDir / "x" / ".." / "smash4_hotreload") && !HR::SameFolder(exeDir, user));
	// 6. CEMU_SMASH4_HOTRELOAD_DIR: that folder alone (a trailing separator taken off); the others looked at; the hint when it's empty
	const fs::path set = base / "mydrop";
	fs::create_directories(set);
	f = HR::DropFolders(fs::path(set.string() + "/"), user, exeDir);
	CHECK(f.size() == 3 && f[0].used && f[0].dir == set && f[0].name == "CEMU_SMASH4_HOTRELOAD_DIR's folder (mydrop)" && !f[1].used && !f[2].used);
	CHECK(HR::DropRoots(f).size() == 1);
	const std::string h2 = HR::DropHint(f);
	CHECK(h2.find("the hot reload folder (CEMU_SMASH4_HOTRELOAD_DIR's folder (mydrop)) is empty, but smash4_hotreload beside Cemu.exe has 2 "
		"file(s)") == 0);
	put(set / "data" / body / "game.bin", 4, 's');
	f = HR::DropFolders(set, user, exeDir);
	CHECK(f[0].files == 1 && HR::DropHint(f).empty());
	CHECK(HR::ListRoots(HR::DropRoots(f), l, why) && l.size() == 1 && l.count(key + "game.bin"));
	// 7. hidden / leftovers aren't counted
	put(user / "smash4_hotreload" / ".git" / "x" / "y.bin", 1, 'h');
	put(user / "smash4_hotreload" / "fighter" / "Thumbs.db", 1, 'h');
	CHECK(HR::CountDropFiles(user / "smash4_hotreload") == 0);
	fs::remove_all(base, ec);
}
#endif

#ifdef SMASH4_HOTRELOAD_0254
// 0254: what the pause for netplay can put back while the game runs (KeptForRun), and the game path of a copy the game opened (CopyGamePath)
static void TestNetplayAside0254()
{
	std::string why;
	// never read this run: its node is all the game has of it (sizes, flags), whatever the kind
	CHECK(!HR::KeptForRun("data/param/item/itemparam.bin", false, why) && why.empty());
	CHECK(!HR::KeptForRun("data/ui/replace/chr/chr_00/chr_00_kirby_01.nut", false, why));
	// read this run, loaded again for every match / menu: put back
	for (const char* p : { "data/fighter/kirby/script/animcmd/body/game.bin", "data/fighter/kirby/model/body/c00/model.nud",
		"data/fighter/kirby/motion/body/main.pac", "data/fighter/kirby/script/msc/kirby.mscsb", "data/param/fighter/fighter_param.bin",
		"data/stage/battlefield/normal/model/model.nud", "data/ui/replace/chr/chr_00/chr_00_kirby_01.nut" })
		CHECK(!HR::KeptForRun(p, true, why) && why.empty());
	// read this run, kept: named
	CHECK(HR::KeptForRun("data/param/item/itemparam.bin", true, why) && why.find("parameter file") != std::string::npos);
	CHECK(HR::KeptForRun("data/param/ui/result_param.bin", true, why) && why.find("parameter file") != std::string::npos);
	// 0221's three: a restart's, read or not
	CHECK(HR::KeptForRun("data(us_en)/ui/message/menu.msbt", false, why) && why.find("0221") != std::string::npos);
	CHECK(HR::KeptForRun("data/ui/lumen/wifi/wifi.lm", false, why));
	// a copy's host path -> its game path (any generation; "/" on every host); anything else: none
	const fs::path kept = fs::path("work") / "kept";
	CHECK(HR::CopyGamePath(kept, kept / "boot" / "data" / "param" / "item" / "itemparam.bin") == "data/param/item/itemparam.bin");
	CHECK(HR::CopyGamePath(kept, kept / "12" / "data(us_en)" / "ui" / "message" / "melee.msbt") == "data(us_en)/ui/message/melee.msbt");
	CHECK(HR::CopyGamePath(kept, fs::path("mods") / "data" / "x.bin").empty());
	CHECK(HR::CopyGamePath(kept, kept / "boot").empty());
	CHECK(HR::CopyGamePath(fs::path(), kept / "boot" / "data" / "x.bin").empty());
}
#endif

#ifdef SMASH4_HOTRELOAD_0261
// a parameter file as the game's typed stream reads it: FF FF 00 00, no names, then values (type byte, value): a float, a group of `n`
// entries {u32, s8}, a string
static HR::Bytes ParamFile(float f, uint32_t n, uint32_t v, const std::string& text, bool header = true)
{
	HR::Bytes b;
	auto u32 = [&](uint32_t x) { for (int k = 3; k >= 0; k--) b.push_back((uint8_t)(x >> (8 * k))); };
	if (header)
		u32(0xFFFF0000), u32(0);
	uint32_t fb;
	memcpy(&fb, &f, 4);
	b.push_back(7), u32(fb);
	b.push_back(0x20), u32(n);
	for (uint32_t k = 0; k < n; k++)
		b.push_back(5), u32(v + k), b.push_back(2), b.push_back((uint8_t)k);
	b.push_back(8), u32((uint32_t)text.size());
	b.insert(b.end(), text.begin(), text.end());
	return b;
}

static void TestParams0261()
{
	std::string why;
	// which files: data/param/ (and a region's), not fighter_param*.bin (0244's) or 0221's ui_button_sequence.bin
	CHECK(HR::IsParamFile("data/param/item/item_common_param.bin"));
	CHECK(HR::IsParamFile("data/param/enemy/gl/enemy_param.bin"));
	CHECK(HR::IsParamFile("data(us_en)/param/ui/ui_character_db.bin"));
	CHECK(!HR::IsParamFile("data/param/fighter/fighter_param.bin"));
	CHECK(!HR::IsParamFile("data/param/ui/ui_button_sequence.bin"));
	CHECK(!HR::IsParamFile("data/stage/end/Cave/param/Cave_stprm.bin"));
	CHECK(!HR::IsParamFile("data/fighter/kirby/script/animcmd/body/game.bin"));
	CHECK(HR::ParamGamePath("data/param/item/item_common_param.bin") == "param/item/item_common_param.bin");
	CHECK(HR::ParamGamePath("data(us_en)/param/ui/x.bin") == "param/ui/x.bin");

	// the layout: values may change; a group's count, a text, a value's type, the header may not
	const HR::Bytes base = ParamFile(1.5f, 3, 10, "abc");
	std::vector<uint64_t> shape;
	size_t end = 0;
	CHECK(HR::ParamShapeOf(base, shape, end, why) && end == base.size() && shape.size() == 1 + 1 + 1 + 6 + 2);
	CHECK(HR::SameParamShape(base, ParamFile(2.75f, 3, 99, "abc"), why));
	HR::Bytes padded = ParamFile(2.75f, 3, 99, "abc");
	padded.resize(padded.size() + 13, 0);           // (a copy served longer than the file)
	CHECK(HR::SameParamShape(base, padded, why));
	CHECK(!HR::SameParamShape(base, ParamFile(1.5f, 4, 10, "abc"), why) && why.find("group 1 has 4 entries, the game's 3") != std::string::npos);
	CHECK(!HR::SameParamShape(base, ParamFile(1.5f, 3, 10, "abd"), why) && why.find("text") != std::string::npos);
	CHECK(!HR::SameParamShape(base, ParamFile(1.5f, 3, 10, "abcd"), why));
	HR::Bytes retyped = base;
	retyped[8] = 5;                                  // the float now a u32
	CHECK(!HR::SameParamShape(base, retyped, why) && why.find("type") != std::string::npos);
	HR::Bytes junk = base;
	junk[8] = 0x0A;
	CHECK(!HR::ParamShapeOf(junk, shape, end, why) && why.find("0x0a at 0x8") != std::string::npos);
	CHECK(!HR::SameParamShape(junk, base, why) && why.find("the game's copy") != std::string::npos);
	CHECK(HR::SameParamShape(ParamFile(1.5f, 2, 1, "x", false), ParamFile(9.0f, 2, 7, "x", false), why));   // no header (0x033B452C)
	CHECK(!HR::SameParamShape(ParamFile(1.5f, 2, 1, "x", false), ParamFile(1.5f, 2, 1, "x", true), why));
	HR::Bytes cut = base;
	cut.resize(cut.size() - 2);
	CHECK(!HR::ParamShapeOf(cut, shape, end, why));

	// the readers: those read for 0261 (the item, enemy, effect and Multi-Man objects among them), the 11 that aren't, anything else
	for (uint32_t cb : { 0x03078998u, 0x03078994u, 0x03078748u, 0x03078A20u, 0x02DC6EDCu, 0x02DC6F10u, 0x02D88CCCu, 0x02825284u })
		CHECK(!HR::ParamCallbackRefused(cb, why));
	CHECK(HR::ParamCallbackRefused(0x02EB8134, why) && why.find("0x02eb8134") != std::string::npos);
	CHECK(HR::ParamCallbackRefused(0x021FC0AC, why));
	CHECK(HR::ParamCallbackRefused(0x02000000, why));

	// the guest: a packed param file's node loaded, two param objects parsed from it, one from another file, in the game's list
	using namespace HR::A;
	FakeGuest g;
	Tree t(g);
	t.Folder("data/param/");
	t.Folder("data/param/item/");
	const HR::Bytes now = ParamFile(2.75f, 3, 99, "abc");
	const uint32_t data = 0x10450000, other = 0x10451000;
	g.Write(data, base.data(), base.size());
	const uint32_t node = t.File("data/param/item/item_common_param.bin", 1, (uint32_t)base.size(), data, 8, 0);
	const uint32_t node2 = t.File("data/param/item/item_game_param.bin", 1, 16, other, 8, 0);
	const uint32_t cold = t.File("data/param/item/item_gen_param.bin", 1, (uint32_t)base.size(), 0, 0, 0);
	g.resNodes["param/item/item_common_param.bin"] = node;
	const uint32_t o1 = 0x10460000, o2 = 0x10460100, o3 = 0x10460200;
	auto obj = [&](uint32_t o, uint32_t n, uint32_t cb, uint32_t next) {
		g.W32(o + PARAM_NODE, n), g.W32(o + PARAM_CB, cb), g.W32(o + PARAM_NEXT, next), g.W32(o + PARAM_POST, 0);
	};
	obj(o1, node, 0x03078998, o2), obj(o2, node2, 0x03078994, o3), obj(o3, node, 0x03078998, 0);
	g.W32(PARAM_LIST_HEAD, o1);
	uint32_t walked = 0;
	CHECK((HR::ParamObjectsOf(g, node, node, walked) == std::vector<uint32_t>{ o1, o3 }) && walked == 3);
	g.W32(o3 + PARAM_NEXT, o1);                       // a loop in the list: walked once
	CHECK(HR::ParamObjectsOf(g, node, node, walked).size() == 2 && walked == 3);
	g.W32(o3 + PARAM_NEXT, 0);

	// a group's count changed: nothing written, nothing called
	HR::ParamReload r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", ParamFile(2.75f, 4, 99, "abc"), true);
	CHECK(r.result == HR::ParamReload::Refused && r.why.find("group 1") != std::string::npos && g.resCtors == 0 && g.parsedObjs.empty());
	CHECK(g.m[data + 9 - FakeGuest::BASE] == base[9]);
	// an object with a step after its parse, or a reader not read: refused, nothing written
	g.W32(o3 + PARAM_POST, 0x02001234);
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Refused && r.why.find("after its parse") != std::string::npos && g.parsedObjs.empty());
	g.W32(o3 + PARAM_POST, 0);
	g.W32(o3 + PARAM_CB, 0x02EB8134);
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Refused && r.why.find("reader") != std::string::npos && g.parsedObjs.empty());
	CHECK(g.m[data + 9 - FakeGuest::BASE] == base[9]);
	g.W32(o3 + PARAM_CB, 0x03078998);
	// only values changed: written over the node's copy (sizes, flags, block untouched), each object parsed by the game's three calls
	const HR::NodeInfo before = HR::ReadNode(g, node);
	const size_t newsBefore = g.deleted.size();
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", padded, true);
	const HR::NodeInfo after = HR::ReadNode(g, node);
	CHECK(r.result == HR::ParamReload::Reloaded && r.objects == 2 && r.parsed == 2 && r.failed == 0);
	CHECK((g.parsedObjs == std::vector<uint32_t>{ o1, o3 }) && g.resCtors == 2 && g.resDtors == 2 && g.deleted.size() == newsBefore + 1);
	CHECK(after.data == before.data && after.dec == before.dec && after.cmp == before.cmp && after.flags == before.flags);
	bool same = true;
	for (size_t k = 0; k < now.size(); k++)
		same = same && g.m[data + k - FakeGuest::BASE] == now[k];
	CHECK(same);
	CHECK(g.R32(o1 + 0x24) == g.R32(data + 9) && g.R32(o1 + 0x24) != 0);   // the parse read the new value
	CHECK(g.R32(o2 + 0x24) == 0);                    // another file's object: not parsed
	// again with the same bytes: parsed again (nothing written)
	g.parsedObjs.clear();
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Reloaded && r.parsed == 2);
	CHECK(std::any_of(r.lines.begin(), r.lines.end(), [](const std::string& l) { return l.find("has these bytes already") != std::string::npos; }));
	// bytes only (fighter_param*.bin: 0244 calls FighterParamManager): written, no object parsed
	g.parsedObjs.clear();
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", ParamFile(4.0f, 3, 1, "abc"), false);
	CHECK(r.result == HR::ParamReload::Written && g.parsedObjs.empty() && g.R32(data + 9) == 0x40800000);
	// no object parsed from it now (a menu's file whose menu isn't open): written for the next parse
	g.W32(PARAM_LIST_HEAD, o2);
	g.W32(o2 + PARAM_NEXT, 0);
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Written && r.objects == 0 && g.parsedObjs.empty());
	// the Resource is another node (a path the game resolves elsewhere): not parsed
	g.W32(PARAM_LIST_HEAD, o1);
	g.resNodes["param/item/item_common_param.bin"] = node2;
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Written && r.failed == 1 && g.parsedObjs.empty());
	// not loaded: what the game parsed can't be compared (the node's sizes for its next load instead); no node at all
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_gen_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Refused && r.why.rfind("not loaded", 0) == 0);
	(void)cold;
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/nothing.bin", now, true);
	CHECK(r.result == HR::ParamReload::Refused && r.why.rfind("the game has no node", 0) == 0);
	// longer than the game's copy (its layout the same only up to zeros): refused
	HR::Bytes tiny = base;
	g.W32(node + 0x28, (uint32_t)base.size() - 1);
	r = HR::ReloadParamFile(g, t.ctx, "data/param/item/item_common_param.bin", now, true);
	CHECK(r.result == HR::ParamReload::Refused);
	g.W32(node + 0x28, (uint32_t)base.size());

	// the plan: a parameter file and a packed fighter_param*.bin at the next reset / set-up; others as they were
	HR::Plan plan;
	plan.items.push_back(ItemFor("data/param/item/item_common_param.bin", now));
	plan.items.push_back(ItemFor("data/param/fighter/fighter_param.bin", now));
	plan.items.back().when = HR_HELD;
	plan.items.push_back(ItemFor("data/param/ui/ui_button_sequence.bin", now));
	plan.items.back().when = HR::When::Restart;
	plan.items.push_back(ItemFor("data/fighter/kirby/model/body/c00/model.nud", now));
	plan.items.back().when = HR_HELD;
	plan.items.push_back(ItemFor("data/param/item/item_gen_param.bin", HR::Bytes()));
	HR::ParamsAtSafePoints(plan);
	CHECK(plan.items[0].when == HR::When::Reset && plan.items[0].why.find("0261") != std::string::npos);
	CHECK(plan.items[1].when == HR::When::Reset);
	CHECK(plan.items[2].when == HR::When::Restart);
	CHECK(plan.items[3].when == HR_HELD);
	CHECK(plan.items[4].when == HR::When::NextLoad);  // (no bytes)
}
#endif


#ifdef SMASH4_HOTRELOAD_0263
// 0263: netplay sets aside every hot-reloaded file. The ways (a parameter file in place, 0221's by their node once let go, a kind the game
// may keep named); the modpack's bytes (a loose file, a packed folder's slice raw and compressed, a region's package, none on the PC); two
// PCs on fake memory: A booted on the hot reload folder (the user's fighter_param_vl_toonlink.bin an override in the packed param/, loaded,
// flags 0xa008, refs 0) and with item_common_param.bin read again by 0261 (its two param objects parsed with the folder's values), B clean:
// after A's put-back both games hold the same bytes and the same parsed values; the folder's values back at the resume (0261's own reload);
// a refusal only for what can't be put back (a layout that isn't the modpack's, a parameter file parsed and no longer loaded, a loaded file
// with no modpack bytes on the PC), and a wait for what the game is reading or 0221 edited
static void TestNetRevert0263(const fs::path& out)
{
	std::string why;
	CHECK(HR::AsideWayOf("data/param/fighter/fighter_param_vl_toonlink.bin", true, why) == HR::AsideWay::Param);
	CHECK(HR::AsideWayOf("data/param/fighter/fighter_param.bin", false, why) == HR::AsideWay::Param);
	CHECK(HR::AsideWayOf("data/param/item/itemparam.bin", true, why) == HR::AsideWay::Param);
	CHECK(HR::AsideWayOf("data(us_en)/param/ui/ui_character_db.bin", true, why) == HR::AsideWay::Param);
	CHECK(HR::AsideWayOf("data/param/ui/ui_button_sequence.bin", true, why) == HR::AsideWay::Af0221);
	CHECK(HR::AsideWayOf("data(us_en)/ui/message/menu.msbt", false, why) == HR::AsideWay::Af0221);
	CHECK(HR::AsideWayOf("data/ui/lumen/wifi/wifi.lm", true, why) == HR::AsideWay::Af0221);
	CHECK(HR::AsideWayOf("data/fighter/kirby/model/body/c00/model.nud", true, why) == HR::AsideWay::Node);
	CHECK(HR::AsideWayOf("data/camera/fighter/kirby/j02.bin", true, why) == HR::AsideWay::Held && why.find("isn't a kind") != std::string::npos);
	CHECK(HR::AsideWayOf("data/camera/fighter/kirby/j02.bin", false, why) == HR::AsideWay::Node);

	// the modpack's bytes
	const HR::Bytes vlMod = ParamFile(1.1f, 2, 7, "tl"), vlHot = ParamFile(1.9f, 2, 70, "tl"), icMod = ParamFile(2.0f, 3, 5, "abc"),
		icHot = ParamFile(8.5f, 3, 50, "abc"), looseMod = ParamFile(3.0f, 1, 1, "x");
	HR::Bytes icZ(compressBound(icMod.size()));
	uLongf zn = (uLongf)icZ.size();
	CHECK(compress2(icZ.data(), &zn, icMod.data(), (uLong)icMod.size(), 9) == Z_OK);
	icZ.resize(zn);
	const fs::path m = out / "m0263";
	auto put = [&](const fs::path& f, const HR::Bytes& b) {
		fs::create_directories(f.parent_path());
		std::ofstream(f, std::ios::binary).write((const char*)b.data(), (std::streamsize)b.size());
	};
	HR::Bytes pack(0x40, 0xEE);                       // (another file's bytes first)
	const uint32_t vlOff = (uint32_t)pack.size();
	pack.insert(pack.end(), vlMod.begin(), vlMod.end());
	const uint32_t icOff = (uint32_t)pack.size();
	pack.insert(pack.end(), icZ.begin(), icZ.end());
	pack.insert(pack.end(), 0x20, 0xDD);
	put(m / "data" / "param" / "packed", pack);
	put(m / "data(us_en)" / "param" / "packed", HR::Bytes(pack.size(), 0x11));   // (a region's package: its own bytes)
	put(m / "data" / "stage" / "x.bin", looseMod);
	HR::Table mod;
	const std::string VL = "data/param/fighter/fighter_param_vl_toonlink.bin", IC = "data/param/item/item_common_param.bin",
		LO = "data/stage/x.bin";
	mod.e = { E("data/", 0, 0, 0, 0x200), E("data/param/", 0, (uint32_t)pack.size(), (uint32_t)pack.size(), 0x600),
		E("data/param/fighter/", 0, 0, 0, 0x200), E(VL, vlOff, (uint32_t)vlMod.size(), (uint32_t)vlMod.size(), 0x2),
		E("data/param/item/", 0, 0, 0, 0x200), E(IC, icOff, (uint32_t)icZ.size(), (uint32_t)icMod.size(), 0x2),
		E("data/param/item/gone.bin", 0x10000, 16, 16, 0x2), E("data/stage/", 0, 0, 0, 0x200),
		E(LO, 0, (uint32_t)looseMod.size(), (uint32_t)looseMod.size(), 0x400), E("data/stage/y.bin", 0, 9, 9, 0x400) };
	mod.Index();
	HR::Listing disk;
	auto df = [&](const std::string& k, const fs::path& h, bool drop = false) {
		HR::DiskFile f;
		f.host = h, f.size = fs::file_size(h), f.drop = drop;
		disk[k] = f;
	};
	df("data/param/packed", m / "data" / "param" / "packed");
	df("data(us_en)/param/packed", m / "data(us_en)" / "param" / "packed");
	df(LO, m / "data" / "stage" / "x.bin");
	HR::Bytes b;
	CHECK(HR::ModpackBytes(mod, VL, VL, disk, b, why) && b == vlMod);
	CHECK(HR::ModpackBytes(mod, IC, std::string(), disk, b, why) && b == icMod);           // (inflated)
	CHECK(HR::ModpackBytes(mod, LO, LO, disk, b, why) && b == looseMod);
	CHECK(HR::ModpackBytes(mod, VL, "data(us_en)/param/fighter/fighter_param_vl_toonlink.bin", disk, b, why) && b == HR::Bytes(vlMod.size(), 0x11));
	CHECK(!HR::ModpackBytes(mod, "data/param/item/gone.bin", std::string(), disk, b, why) && why.find("shorter") != std::string::npos);
	CHECK(!HR::ModpackBytes(mod, "data/stage/y.bin", std::string(), disk, b, why) && why.find("the game's own") != std::string::npos);
	CHECK(!HR::ModpackBytes(mod, "data/nothing.bin", std::string(), disk, b, why) && b.empty());
	df(LO, m / "data" / "param" / "packed");          // (its size isn't the table's)
	CHECK(!HR::ModpackBytes(mod, LO, LO, disk, b, why) && why.find("bytes, the modpack's table says") != std::string::npos);
	disk.erase("data/param/packed");
	disk.erase("data(us_en)/param/packed");
	df("data/param/packed", m / "data" / "param" / "packed", true);   // (the hot reload folder's: never the modpack's)
	CHECK(!HR::ModpackBytes(mod, VL, VL, disk, b, why) && why.find("isn't in the modpack on this PC") != std::string::npos);

	// two PCs. served: the folder's copy's length (max of the file and its packed copy, zeros after)
	using namespace HR::A;
	const uint32_t served = (uint32_t)vlHot.size() + 24;
	struct Pc
	{
		FakeGuest g;
		Tree t{ g };
		uint32_t vl = 0, ic = 0, vlData = 0x10450000, icData = 0x10451000, o1 = 0x10460000, o2 = 0x10460100, o3 = 0x10460200;
	};
	auto make = [&](Pc& pc, bool hot) {
		pc.t.Folder("data/param/");
		pc.t.Folder("data/param/fighter/");
		pc.t.Folder("data/param/item/");
		HR::Bytes v = hot ? vlHot : vlMod;
		if (hot)
			v.resize(served, 0);
		pc.g.Write(pc.vlData, v.data(), v.size());
		pc.vl = pc.t.File(VL, 1, (uint32_t)v.size(), pc.vlData, hot ? 0xa008 : 0x0108, 0);
		pc.g.Write(pc.icData, (hot ? icHot : icMod).data(), icMod.size());
		pc.ic = pc.t.File(IC, 1, (uint32_t)icMod.size(), pc.icData, hot ? 0xa008 : 0x0108, 0);
		pc.g.resNodes["param/item/item_common_param.bin"] = pc.ic;
		auto obj = [&](uint32_t o, uint32_t cb, uint32_t next) {
			pc.g.W32(o + PARAM_CB, cb), pc.g.W32(o + PARAM_NEXT, next), pc.g.W32(o + PARAM_POST, 0);
		};
		obj(pc.o1, 0x03078998, pc.o2), obj(pc.o2, 0x03078994, pc.o3), obj(pc.o3, 0x03078998, 0);
		pc.g.W32(PARAM_LIST_HEAD, pc.o1);
		for (uint32_t o : { pc.o1, pc.o3 })                // the boot's parse: the node at +0, a value read
			pc.g.W32(o + PARAM_NODE, pc.ic), pc.g.W32(o + 0x24, pc.g.R32(pc.icData + 9));
	};
	Pc a, c;
	make(a, true);
	make(c, false);
	CHECK(a.g.R32(a.o1 + 0x24) != c.g.R32(c.o1 + 0x24));
	auto item = [&](const std::string& path, const HR::Bytes& data, bool inPack) {
		HR::Item it;
		it.path = it.vpath = path;
		it.kind = HR::KindOf(path);
		it.data = data;
		it.inPack = inPack;
		it.package = inPack ? "data/param/" : "";
		it.fromDrop = true;
		return it;
	};
	// A: the held packed fighter_param_vl (the user's): its bytes the modpack's, its node's sizes and flags kept (served the modpack's copy)
	HR::NetRevert r = HR::RevertForNetplay(a.g, a.t.ctx, item(VL, vlMod, true), HR::AsideWay::Param, true, true, true, std::string());
	CHECK(r.result == HR::NetRevert::InPlace && !r.clean && r.pr.result == HR::ParamReload::Written);
	CHECK(HR::ReadNode(a.g, a.vl).flags == 0xa008 && HR::ReadNode(a.g, a.vl).dec == served && a.g.parsedObjs.empty());
	// ... and 0261's item_common_param.bin: its two objects parsed again from the modpack's bytes
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, true, true, true, std::string());
	CHECK(r.result == HR::NetRevert::InPlace && r.pr.result == HR::ParamReload::Reloaded && r.pr.parsed == 2);
	CHECK((a.g.parsedObjs == std::vector<uint32_t>{ a.o1, a.o3 }));
	// the two PCs: the same bytes in the game's copies, the same values in its objects
	auto bytes = [](FakeGuest& g, uint32_t at, size_t n) {
		HR::Bytes x(n);
		for (size_t k = 0; k < n; k++)
			x[k] = g.R8(at + (uint32_t)k);
		return x;
	};
	CHECK(bytes(a.g, a.vlData, vlMod.size()) == bytes(c.g, c.vlData, vlMod.size()));
	CHECK(bytes(a.g, a.vlData + (uint32_t)vlMod.size(), served - vlMod.size()) == HR::Bytes(served - vlMod.size(), 0));   // (zeros after)
	CHECK(bytes(a.g, a.icData, icMod.size()) == bytes(c.g, c.icData, icMod.size()));
	CHECK(a.g.R32(a.o1 + 0x24) == c.g.R32(c.o1 + 0x24) && a.g.R32(a.o3 + 0x24) == c.g.R32(c.o3 + 0x24));
	// the resume: 0261's own reload with the folder's bytes gives the folder's values back
	HR::ParamReload pr = HR::ReloadParamFile(a.g, a.t.ctx, IC, icHot, true);
	CHECK(pr.result == HR::ParamReload::Reloaded && a.g.R32(a.o1 + 0x24) == a.g.R32(a.icData + 9) && a.g.R32(a.o1 + 0x24) != c.g.R32(c.o1 + 0x24));
	pr = HR::ReloadParamFile(a.g, a.t.ctx, VL, vlHot, false);
	CHECK(pr.result == HR::ParamReload::Written && bytes(a.g, a.vlData, vlHot.size()) == vlHot);
	// put back again (a second room): the same bytes again
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, true, true, true, std::string()).result ==
		HR::NetRevert::InPlace && a.g.R32(a.o1 + 0x24) == c.g.R32(c.o1 + 0x24));

	// what can't be put back, and what waits
	HR::Bytes grown = ParamFile(2.0f, 4, 5, "abc");                  // (the modpack's has a group of 4: the game's copy 3)
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(IC, grown, true), HR::AsideWay::Param, true, true, true, std::string());
	CHECK(r.result == HR::NetRevert::Held && r.why.find("its layout isn't the modpack's") != std::string::npos);
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(VL, HR::Bytes(), true), HR::AsideWay::Param, true, true, true, "its packed folder data/param/ "
		"isn't in the modpack on this PC (the game's own, in its archives)");
	CHECK(r.result == HR::NetRevert::Held && r.why.find("the game's own") != std::string::npos);
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(VL, vlMod, true), HR::AsideWay::Param, true, true, false, std::string());
	CHECK(r.result == HR::NetRevert::Held && r.why.find("couldn't be written") != std::string::npos);   // (no copy for a node kept as it is)
	a.g.W16(a.ic + 0x10, 0xa00A);
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, true, true, true, std::string()).result ==
		HR::NetRevert::Wait);                         // being read
	a.g.W16(a.ic + 0x10, 0xa000);                     // not loaded, its objects still parsed from it: only a restart
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, true, true, true, std::string());
	CHECK(r.result == HR::NetRevert::Held && r.why.find("2 param object(s)") != std::string::npos && r.why.find("restart") != std::string::npos);
	a.g.W32(a.o1 + PARAM_NODE, 0), a.g.W32(a.o3 + PARAM_NODE, 0);   // (no object parsed from it now: its node, as 0254's)
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, true, true, true, std::string()).result == HR::NetRevert::Node);
	a.g.W16(a.vl + 0x10, 0xa000);                     // a fighter_param*.bin not loaded: its node (the next set-up reads it)
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item(VL, vlMod, true), HR::AsideWay::Param, true, true, true, std::string()).result == HR::NetRevert::Node);
	// a loose one the game doesn't reference: in place, then its node brought back too (clean)
	a.t.Folder("data/param/ui/");
	const uint32_t uiData = 0x10452000;
	const HR::Bytes uiHot = ParamFile(5.0f, 1, 9, "u"), uiMod = ParamFile(6.0f, 1, 8, "u");
	a.g.Write(uiData, uiHot.data(), uiHot.size());
	a.t.File("data/param/ui/ui_character_db.bin", 1, (uint32_t)uiHot.size(), uiData, 0x2108, 0);
	r = HR::RevertForNetplay(a.g, a.t.ctx, item("data/param/ui/ui_character_db.bin", uiMod, false), HR::AsideWay::Param, true, true, false,
		std::string());
	CHECK(r.result == HR::NetRevert::InPlace && r.clean && bytes(a.g, uiData, uiMod.size()) == uiMod);
	// 0221's: loaded (edited as it loaded): wait; let go of: its node
	const uint32_t lm = a.t.File("data/param/ui/ui_button_sequence.bin", 1, 64, 0x10453000, 0x2108, 0);
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item("data/param/ui/ui_button_sequence.bin", HR::Bytes(), false), HR::AsideWay::Af0221, true, true,
		true, std::string()).result == HR::NetRevert::Wait);
	a.g.W16(lm + 0x10, 0x2100);
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item("data/param/ui/ui_button_sequence.bin", HR::Bytes(), false), HR::AsideWay::Af0221, true, true,
		true, std::string()).result == HR::NetRevert::Node);
	// 0261's words not this exe's: a parameter file the game parsed (read this run) can't be read again
	a.g.W16(a.ic + 0x10, 0xa008);
	r = HR::RevertForNetplay(a.g, a.t.ctx, item(IC, icMod, true), HR::AsideWay::Param, false, true, true, std::string());
	CHECK(r.result == HR::NetRevert::Held && r.why.find("0261's words") != std::string::npos);
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item(VL, vlMod, true), HR::AsideWay::Param, false, true, true, std::string()).result ==
		HR::NetRevert::Node);                         // (not loaded now)
	// no node: its redirect only
	CHECK(HR::RevertForNetplay(a.g, a.t.ctx, item("data/param/item/none.bin", icMod, true), HR::AsideWay::Param, true, true, true,
		std::string()).result == HR::NetRevert::Node);
}
#endif

int main(int argc, char** argv)
{
	const fs::path out = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "hotreload_test";
	fs::create_directories(out);
	TestTable();
	TestWatcher();
	TestPlan();
	TestListRoots(out);
	TestGuest();
	TestGameTable(out);                              // 0245
	TestDropPaths();
	TestMergeDrop();
	TestDropPlan(out);
	TestBootOverlay(out);
	TestUserTables0253();                            // 0253
	TestUnnamedRoot();
#ifdef SMASH4_HOTRELOAD_0246
	TestDropFolders(out);                            // 0246
#endif
#ifdef SMASH4_HOTRELOAD_0254
	TestNetplayAside0254();                          // 0254
#endif
#ifdef SMASH4_HOTRELOAD_0261
	TestParams0261();                                // 0261
#endif
#ifdef SMASH4_HOTRELOAD_0263
	TestNetRevert0263(out);                          // 0263
#endif
	printf("hotreload_test: %d checks, %d failed\n", s_ok + s_fail, s_fail);
	return s_fail ? 1 : 0;
}
