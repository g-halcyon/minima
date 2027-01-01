// selftest.cpp — proves the core is genuinely platform-independent: it includes every
// core header WITHOUT windows.h / WebView2 / any platform API and exercises the logic.
// If this compiles and runs on a toolchain, the core is portable to that toolchain.
//
// Not part of the app build. Build & run standalone (needs the SQLite object build.bat
// makes, or compile vendor/sqlite/sqlite3.c alongside with -DSQLITE_ENABLE_FTS5), e.g.:
//   cl /nologo /std:c++17 /EHsc /utf-8 /I vendor\sqlite src\core\selftest.cpp build\sqlite3.obj /Fe:build\selftest.exe
//   build\selftest.exe
// or on any platform with a C++17 compiler:
//   cc -c -DSQLITE_ENABLE_FTS5 vendor/sqlite/sqlite3.c -o build/sqlite3.o
//   c++ -std=c++17 -Ivendor/sqlite src/core/selftest.cpp build/sqlite3.o -o build/selftest && ./build/selftest
#include <cassert>
#include <cwchar>
#include <cstdio>

#include "adblock.h"
#include "ai_models.h"
#include "catalog.h"
#include "filters.h"
#include "importer.h"
#include "json.h"
#include "memory.h"
#include "models.h"
#include "reader.h"
#include "storage.h"
#include "ui_assets.h"
#include "urls.h"
#include "version.h"

using namespace minima;

int main() {
    int failures = 0;
    auto check = [&](const char* name, bool ok) {
        std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) failures++;
    };

    // URL vs. search resolution.
    check("url passthrough", ResolveInputToUrl(L"https://a.com", L"S?q=") == L"https://a.com");
    check("bare domain -> https", ResolveInputToUrl(L"example.com", L"S?q=") == L"https://example.com");
    check("query -> search+encode", ResolveInputToUrl(L"hello world", L"S?q=") == L"S?q=hello+world");

    // Search-engine + AI-model lookup.
    check("search engine lookup", FindSearchEngine(L"google").id == std::wstring(L"google"));
    check("search engine default", FindSearchEngine(L"nope").id == std::wstring(L"mojeek"));
    check("ai model lookup", FindAiModel(L"gemma-3-4b").id == std::wstring(L"gemma-3-4b"));

    // Ad-host matching (case-insensitive, subdomain-aware).
    check("adhost exact", IsAdHost(L"doubleclick.net"));
    check("adhost subdomain", IsAdHost(L"ads.DOUBLECLICK.net"));
    check("adhost miss", !IsAdHost(L"example.com"));

    // Filter lists: the EasyList syntax the content blocker relies on.
    {
        check("registrable domain", RegistrableDomain("a.b.example.co.uk") == "example.co.uk" &&
                                        RegistrableDomain("cdn.example.com") == "example.com" &&
                                        RegistrableDomain("10.0.0.1") == "10.0.0.1");
        FilterEngine f;
        f.AddList("[Adblock Plus 2.0]\r\n! comment\r\n"
                  "||ads.example^$third-party\r\n"
                  "||tracker.example^\r\n"
                  "@@||tracker.example/allowed.js$script\r\n"
                  "||must.example^$important\r\n@@||must.example^\r\n"
                  "/banner/*/img^\r\n"
                  "-advert-728.\r\n"
                  "|https://start.example/x\r\n"
                  ".swf|\r\n"
                  "||cdn.example/lib.js$script,domain=news.example|~sports.news.example\r\n"
                  "||noimg.example^$~image\r\n"
                  "||pop.example^$popup\r\n"
                  "||docs.example^$document\r\n"
                  "||csp.example^$csp=script-src 'none'\r\n"
                  "/^https?:re[a-z]+/$script\r\n"
                  "@@||quiet.example^$generichide\r\n@@||off.example^$document\r\n"
                  "||wild.*.example^\r\n");
        f.AddList("##.ad-box\n###sponsor\n##.ad-box > .inner\n##a[href^=\"https://ads.\"]\n"
                  "news.example,~sports.news.example##.promo\nshop.*##.deal\n"
                  "fine.example#@#.ad-box\n~kept.example##.Generic-Case\nx.example#?#.p:has-text(Ad)\n");
        f.Build();
        const uint32_t S = FilterEngine::kScript, I = FilterEngine::kImage;
        check("filter: host rule, third-party only", f.ShouldBlock("https://x.ads.example/a.js", S, "site.com") &&
                                                         !f.ShouldBlock("https://ads.example/a.js", S, "www.ads.example"));
        check("filter: host rule is not a substring match", !f.ShouldBlock("https://notads.example/", S, "site.com") &&
                                                                !f.ShouldBlock("https://site.com/?u=tracker.example", S, "b.com"));
        check("filter: exception", f.ShouldBlock("https://tracker.example/t.js", S, "site.com") &&
                                       !f.ShouldBlock("https://tracker.example/allowed.js", S, "site.com") &&
                                       f.ShouldBlock("https://tracker.example/allowed.js", I, "site.com"));
        check("filter: important beats exception", f.ShouldBlock("https://must.example/", S, "site.com"));
        check("filter: wildcard + separator", f.ShouldBlock("https://s.com/banner/7/img?x=1", I, "s.com") &&
                                                  f.ShouldBlock("https://s.com/banner/7/img", I, "s.com") &&
                                                  !f.ShouldBlock("https://s.com/banner/7/imgs", I, "s.com"));
        check("filter: plain substring", f.ShouldBlock("https://s.com/a-advert-728.png", I, "s.com"));
        check("filter: start/end anchors", f.ShouldBlock("https://start.example/xyz", I, "s.com") &&
                                               !f.ShouldBlock("https://s.com/?https://start.example/x", I, "s.com") &&
                                               f.ShouldBlock("https://s.com/a.swf", FilterEngine::kObject, "s.com") &&
                                               !f.ShouldBlock("https://s.com/a.swf?b", FilterEngine::kObject, "s.com"));
        check("filter: domain= with exclusion", f.ShouldBlock("https://cdn.example/lib.js", S, "www.news.example") &&
                                                    !f.ShouldBlock("https://cdn.example/lib.js", S, "sports.news.example") &&
                                                    !f.ShouldBlock("https://cdn.example/lib.js", S, "other.example"));
        check("filter: negated type", f.ShouldBlock("https://noimg.example/a", S, "s.com") &&
                                          !f.ShouldBlock("https://noimg.example/a", I, "s.com"));
        check("filter: popup only", f.ShouldBlock("https://pop.example/", FilterEngine::kPopup, "s.com") &&
                                        !f.ShouldBlock("https://pop.example/a.js", S, "s.com"));
        check("filter: unsupported rules are dropped, not misapplied",
              !f.ShouldBlock("https://docs.example/", S, "s.com") && !f.ShouldBlock("https://csp.example/", S, "s.com") &&
                  !f.ShouldBlock("https://s.com/real.js", S, "s.com"));
        check("filter: wildcard host", f.ShouldBlock("https://wild.a.example/", S, "s.com"));
        auto has = [](const std::vector<std::string>& v, const char* s) { return std::find(v.begin(), v.end(), s) != v.end(); };
        auto page = f.SelectorsForPage("https://www.news.example/story");
        check("hide: site rules + unkeyed generic", has(page, ".promo") && has(page, "a[href^=\"https://ads.\"]") && !has(page, ".ad-box"));
        check("hide: excluded subdomain", !has(f.SelectorsForPage("https://sports.news.example/"), ".promo"));
        check("hide: any-suffix domain", has(f.SelectorsForPage("https://shop.co.uk/"), ".deal") &&
                                             has(f.SelectorsForPage("https://m.shop.de/"), ".deal"));
        auto names = f.SelectorsForNames("https://s.com/", ".ad-box\n#sponsor\n.Generic-Case\n.other");
        check("hide: generic by class/id", names.size() == 4 && has(names, ".ad-box > .inner") && has(names, ".Generic-Case"));
        check("hide: exceptions", !has(f.SelectorsForNames("https://fine.example/", ".ad-box"), ".ad-box") &&
                                      f.SelectorsForNames("https://kept.example/", ".Generic-Case").empty());
        check("hide: generichide / document exemptions",
              f.SelectorsForNames("https://quiet.example/", ".ad-box").empty() && f.SelectorsForPage("https://off.example/").empty() &&
                  f.PageExempt("https://off.example/a", FilterEngine::kDocument));
    }

    // Storage round-trips.
    std::vector<BookmarkEntry> bm = {{L"https://x.com", L"X \"quote\""}, {L"https://y.com", L"Y"}};
    check("bookmark round-trip", ParseBookmarks(SerializeBookmarks(bm)).size() == 2 &&
                                 ParseBookmarks(SerializeBookmarks(bm))[0].title == L"X \"quote\"");
    Settings s; s.searchEngine = L"brave"; s.adblock = false;
    Settings s2; ApplySettings(s2, SerializeSettings(s));
    check("settings round-trip", s2.searchEngine == L"brave" && s2.adblock == false);
    Settings s3; s3.aiEnabled = false; s3.aiIdleUnload = false; s3.sleepTabs = false;
    Settings s4; ApplySettings(s4, SerializeSettings(s3));
    check("settings ai/sleep flags round-trip", !s4.aiEnabled && !s4.aiIdleUnload && !s4.sleepTabs);
    Settings s5; ApplySettings(s5, L"{\"searchEngine\":\"bing\",\"adblock\":\"1\"}"); // pre-upgrade file
    check("settings new flags default on", s5.aiEnabled && s5.aiIdleUnload && s5.sleepTabs);
    std::vector<SessionTab> sess = {{L"https://a.com", true, L"A \"t\""}, {L"https://b.com", false}};
    auto sess2 = ParseSession(SerializeSession(sess));
    check("session round-trip with titles", sess2.size() == 2 && sess2[0].current && sess2[0].title == L"A \"t\"" &&
                                             sess2[1].title.empty());
    check("session without titles (old file)", ParseSession(L"[{\"url\":\"https://x\",\"cur\":\"1\"}]").size() == 1);

    SessionTab pinnedTab{L"https://p.com", false, L"P", true};
    check("session pin round-trip", ParseSession(SerializeSession({pinnedTab}))[0].pinned && !sess2[0].pinned);
    Settings s6; s6.adblockAllow = L"a.com\nb.com";
    Settings s7; ApplySettings(s7, SerializeSettings(s6));
    check("settings paused sites round-trip", s7.adblockAllow == L"a.com\nb.com");
    auto zooms = ParseZoom(SerializeZoom({{L"a.com", 1.1}, {L"b.com", 0.8}}));
    check("zoom round-trip", zooms.size() == 2 && zooms[0].host == L"a.com" && zooms[0].zoom == 1.1 && zooms[1].zoom == 0.8);
    check("zoom rejects nonsense", ParseZoom(L"[{\"host\":\"a\",\"pct\":0},{\"host\":\"b\",\"pct\":9000},{\"pct\":110}]").empty());
    check("version compare", IsNewerVersion(L"v1.10.0", L"1.9.9") && IsNewerVersion(L"2.0", L"1.9.9") &&
                                 !IsNewerVersion(L"v1.1.0", L"1.1.0") && !IsNewerVersion(L"v1.0.9", L"1.1.0") &&
                                 !IsNewerVersion(L"nightly", L"1.0.0"));

    // GitHub asset-URL parser.
    std::string json = R"([{"browser_download_url":"https://h/uBlock0_1.2.chromium.zip"}])";
    check("github asset parse", ParseGithubAssetUrl(json, ".chromium.zip").find("uBlock0") != std::string::npos);

    // GitHub web-page fallback parsers (shapes taken from the live pages).
    std::string latestPage = R"(<script>u="/ggml-org/llama.cpp/releases/tag/*name"</script>
      {"url":"/x/releases/tag/b11960\&quot;"} <a href="/ggml-org/llama.cpp/releases/tag/v0.8.0">v0.8.0</a>
      <include-fragment src="https://github.com/ggml-org/llama.cpp/releases/expanded_assets/v0.8.0">)";
    std::string listPage = R"(<a href="/ggml-org/llama.cpp/releases/tag/v0.8.0">x</a>
      <a href="/ggml-org/llama.cpp/releases/tag/b12015">y</a><a href="/ggml-org/llama.cpp/releases/tag/b12015">dup</a>
      <a href="/ggml-org/llama.cpp/releases/tag/b12014">z</a>)";
    auto tags = ParseGithubTags(latestPage);
    check("github tags: expanded_assets first, junk skipped",
          tags.size() == 2 && tags[0] == "v0.8.0" && tags[1] == "b11960");
    auto tags2 = ParseGithubTags(listPage);
    check("github tags in order, deduped", tags2.size() == 3 && tags2[1] == "b12015" && tags2[2] == "b12014");
    std::string assets = R"(<a href="/ggml-org/llama.cpp/releases/download/b12015/llama-b12015-bin-win-cpu-arm64.zip">
      <a href="/ggml-org/llama.cpp/releases/download/b12015/llama-b12015-bin-win-cpu-x64.zip">
      <a href="/ggml-org/llama.cpp/archive/refs/tags/b12015.zip">)";
    check("github download href", ParseGithubDownloadHref(assets, "-bin-win-cpu-x64.zip") ==
                                      "https://github.com/ggml-org/llama.cpp/releases/download/b12015/llama-b12015-bin-win-cpu-x64.zip");
    check("github download href miss", ParseGithubDownloadHref(assets, ".chromium.zip").empty());

    // Memory: FTS query building can't be used for injection; stemming/prefix/snippets work.
    check("fts query terms", BuildFtsQuery(L"Rust allocator!") == L"(\"rust\" OR \"rust\"*) AND (\"allocator\" OR \"allocator\"*)");
    check("fts query strips operators", BuildFtsQuery(L"zz\" OR NEAR(x) *") == L"\"zz\" AND (\"near\" OR \"near\"*)");
    check("fts query drops filler, keeps short words exact", BuildFtsQuery(L"sign in to github") == L"(\"sign\" OR \"sign\"*) AND (\"github\" OR \"github\"*)");
    check("fts query all-stopwords kept", BuildFtsQuery(L"to be") == L"\"to\" AND \"be\"");
    check("fts query empty", BuildFtsQuery(L"!!").empty());
    {
        MemoryStore m;
        check("memory open", m.Open(":memory:"));
        m.Add(L"https://a.example/bloom", L"Bloom filters explained", L"a.example",
              L"A Bloom filter is a space-efficient probabilistic data structure. False positives are possible.", 100, 15);
        m.Add(L"https://blog.b.example/rust", L"Running Rust on microcontrollers", L"b.example",
              L"Embedded developers are running Rust with no allocator at all.", 200, 10);
        auto h1 = m.Search(L"probabilistic", 5);
        check("memory search finds body text", h1.size() == 1 && h1[0].url == L"https://a.example/bloom");
        check("memory snippet marks match", !h1.empty() && h1[0].snippet.find(L'\x02') != std::wstring::npos);
        check("memory stemming (runs -> running)", m.Search(L"runs", 5).size() == 1);
        check("memory stemmed whole word (developer -> developers)", m.Search(L"developer allocators", 5).size() == 1);
        check("memory prefix as you type", m.Search(L"micro", 5).size() == 1);
        check("memory multi-word match (catches FTS syntax errors)", m.Search(L"bloom probabilistic", 5).size() == 1);
        check("memory AND semantics", m.Search(L"bloom rust", 5).empty());
        m.Add(L"https://a.example/bloom", L"Bloom filters explained", L"a.example", L"Now about cuckoo filters.", 300, 4);
        check("memory revisit replaces text", m.Search(L"probabilistic", 5).empty() && m.Search(L"cuckoo", 5).size() == 1 &&
                                                  m.Count() == 2);
        m.ForgetSite(L"b.example"); // subdomain blog.b.example goes too
        check("memory forget site incl. subdomains", m.Count() == 1 && m.Search(L"rust", 5).empty());
        m.Add(L"https://c.example/1", L"one", L"c", L"alpha", 50, 1);
        {
            MemoryStore g;
            g.Open(":memory:");
            std::wstring filler;
            for (int i = 0; i < 300; i++) filler += L"Nothing of interest happens in this sentence. ";
            g.Add(L"https://sea.example/tides", L"Why the sea moves", L"Sea", filler +
                  L"Tides are caused by the gravitational pull of the Moon. Spring tides happen at full moon. " + filler, 100, 900);
            g.Add(L"https://cook.example/bread", L"Bread", L"Cook", L"Knead the dough, then let it rise. " + filler, 200, 900);
            auto p = g.Passages(L"What did that article say causes tides?", 4, 600);
            check("passages: right page, right part, bounded", p.size() == 1 && p[0].url == L"https://sea.example/tides" &&
                      p[0].text.find(L"gravitational pull of the Moon") != std::wstring::npos && p[0].text.size() <= 600);
            check("passages: unrelated question finds nothing", g.Passages(L"Who won the 1998 election in Brazil?", 4, 600).empty());
            check("passages: a page covering too little isn't a source", g.Passages(L"dough futures market regulation treaty", 4, 600).empty());
            g.Add(L"https://bees.example/hive", L"Honey bees", L"Bees", L"Bees keep the hive warm for longer than most insects.", 300, 900);
            g.Add(L"https://cook.example/sourdough", L"Sourdough", L"Cook", L"Sourdough bread keeps longer because lactic acid slows spoilage.", 400, 900);
            p = g.Passages(L"Why does sourdough keep longer than other bread?", 4, 600);
            check("passages: a page sharing only everyday words is left out", p.size() == 1 && p[0].url == L"https://cook.example/sourdough");
            p = g.Passages(L"sourdough bread or spring tides", 4, 600);
            check("passages: two topics, two pages", p.size() == 2);
            check("passages: only filler", g.Passages(L"what did I read about?", 4, 600).empty());
        }
        m.Prune(1);
        check("memory prune keeps newest", m.Count() == 1 && m.Search(L"cuckoo", 5).size() == 1);
        m.Forget(L"https://a.example/bloom");
        check("memory forget page", m.Count() == 0);
    }

    // Import: Chromium bookmarks JSON (nested folders, bar first, escapes) + Firefox ini.
    std::string chromium = R"J({"roots":{
      "other":{"type":"folder","name":"Other bookmarks","children":[
        {"type":"folder","name":"Recipes","children":[{"type":"url","name":"Pie \u00e9 \ud83c\udf70","url":"https://pie.example/"}]},
        {"type":"url","name":"js","url":"javascript:alert(1)"}]},
      "bookmark_bar":{"type":"folder","name":"Bookmarks bar","children":[{"type":"url","name":"Bar","url":"https://bar.example/"}]}}})J";
    auto cb = ParseChromiumBookmarks(chromium);
    check("chromium bookmarks parsed, bar first, non-web skipped",
          cb.size() == 2 && cb[0].url == L"https://bar.example/" && cb[0].folder == L"Bookmarks bar" &&
              cb[1].folder == L"Other bookmarks/Recipes");
    check("chromium unicode escapes incl. surrogates", cb.size() == 2 && cb[1].title == L"Pie \u00e9 \U0001F370");
    bool rel = false;
    std::string ini = "[Profile1]\r\nName=default\r\nIsRelative=1\r\nPath=Profiles/old.default\r\nDefault=1\r\n\r\n"
                      "[Install308046B0AF4A39CB]\r\nDefault=Profiles/abc.default-release\r\nLocked=1\r\n";
    check("firefox default profile (install section wins)",
          ParseFirefoxDefaultProfile(ini, rel) == "Profiles/abc.default-release" && rel);
    std::string ini2 = "[Profile0]\nName=x\nIsRelative=0\nPath=D:\\FF\\p\nDefault=1\n";
    check("firefox default profile (absolute)", ParseFirefoxDefaultProfile(ini2, rel) == "D:\\FF\\p" && !rel);
    std::vector<BookmarkEntry> mine = {{L"https://bar.example/", L"Mine", L""}};
    check("merge bookmarks dedupes", MergeBookmarks(mine, cb) == 1 && mine.size() == 2 && mine[0].title == L"Mine");
    std::vector<HistoryEntry> hist = {{L"https://x/", L"X", 10}};
    check("merge history newest first + dedupe",
          MergeHistory(hist, {{L"https://y/", L"Y", 30}, {L"https://x/", L"X", 20}}, 10) == 1 && hist.size() == 2 &&
              hist[0].url == L"https://y/" && hist[1].time == 20);

    // Tables + UI assets are linked in (non-empty).
    check("catalog present", kExtCatalog[0].name != nullptr);
    check("ui assets present", kChromeHtml[0] == L'<');
    check("reader scripts present", kExtractJs[0] == L'(' && kReaderJs[0] == L'(');

    std::printf(failures ? "\nCORE SELFTEST FAILED (%d)\n" : "\nCORE SELFTEST OK\n", failures);
    return failures ? 1 : 0;
}
