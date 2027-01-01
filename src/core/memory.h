// memory.h — Minima's Memory: a private, on-device full-text index of the pages you've
// read, so "that article about X last week" is findable. SQLite FTS5 (vendored, public
// domain): porter stemming + diacritic folding + prefix index for search-as-you-type,
// BM25 ranking with title matches weighted up. Nothing here touches the network. Part of
// the portable "core" per PORTING.md (plain C++17 + sqlite3).
#pragma once

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <initializer_list>
#include <string>
#include <vector>

#include "sqlite3.h"
#include "utf.h"

namespace minima {

struct MemoryHit {
    std::wstring url, title, site;
    std::wstring snippet; // matched terms wrapped in \x02 … \x03 (the UI turns them into <b>)
    long long visited = 0;
};

/// An excerpt of a remembered page that bears on a question (see MemoryStore::Passages).
struct MemoryPassage {
    std::wstring url, title, site, text;
    long long visited = 0;
};

/// The words of a question worth searching for: everything but filler ("what did that
/// article say about …"), at most 10.
inline std::vector<std::wstring> QuestionTerms(const std::wstring& q) {
    static const wchar_t* const kFiller[] = {
        L"a", L"about", L"am", L"an", L"and", L"any", L"anything", L"are", L"article", L"articles", L"as", L"at", L"be",
        L"been", L"but", L"by", L"can", L"could", L"did", L"do", L"does", L"explain", L"find", L"for", L"from", L"give",
        L"had", L"has", L"have", L"he", L"how", L"i", L"if", L"in", L"is", L"it", L"its", L"me", L"mention", L"mentioned",
        L"my", L"of", L"on", L"or", L"page", L"pages", L"read", L"reading", L"said", L"saw", L"say", L"says", L"she",
        L"should", L"so", L"some", L"something", L"summarize", L"tell", L"than", L"that", L"the", L"their", L"them",
        L"then", L"there", L"these", L"they", L"this", L"those", L"to", L"was", L"we", L"were", L"what", L"when",
        L"where", L"which", L"who", L"why", L"will", L"with", L"would", L"you", L"your"};
    std::vector<std::wstring> out;
    std::wstring tok;
    auto flush = [&] {
        bool keep = tok.size() >= 2 && out.size() < 10 && std::find(out.begin(), out.end(), tok) == out.end();
        for (auto f : kFiller) keep = keep && tok != f;
        if (keep) out.push_back(tok);
        tok.clear();
    };
    for (wchar_t c : q) {
        if (iswalnum(c) || c > 0x2E7F) tok += static_cast<wchar_t>(towlower(c));
        else if (c != L'\'' && c != 0x2019) flush(); // "what's" stays one word
    }
    flush();
    return out;
}

/// FTS5 query for free text typed by the user. Every word is required; each matches either
/// as a whole (stemmed: "eviction" finds "evicted") or as a prefix of a longer word (search
/// as you type: "micro" finds "microcontrollers") — the index is stemmed, so a bare prefix
/// alone would miss inflected forms. Short words match exactly (a 2-letter prefix matches
/// almost everything) and common English filler words are dropped unless that leaves
/// nothing. Only letters/digits survive, so user input can never inject FTS operators.
inline std::wstring BuildFtsQuery(const std::wstring& q) {
    static const wchar_t* const kStop[] = {L"a", L"an", L"and", L"are", L"as", L"at", L"be", L"by", L"for", L"from",
                                           L"how", L"in", L"is", L"it", L"of", L"on", L"or", L"that", L"the", L"this",
                                           L"to", L"was", L"what", L"when", L"where", L"which", L"who", L"why", L"with"};
    std::vector<std::wstring> words, kept;
    std::wstring tok;
    auto flush = [&] {
        if (tok.size() >= 2 && words.size() < 8) words.push_back(tok);
        tok.clear();
    };
    for (wchar_t c : q) {
        if (iswalnum(c) || c > 0x2E7F) tok += static_cast<wchar_t>(towlower(c)); // keep CJK etc. too
        else flush();
    }
    flush();
    for (auto& w : words) {
        bool stop = false;
        for (auto s : kStop) stop = stop || w == s;
        if (!stop) kept.push_back(w);
    }
    if (kept.empty()) kept = words;
    std::wstring out;
    for (auto& w : kept) {
        if (!out.empty()) out += L" AND "; // FTS5 needs it explicit between (..) groups
        out += w.size() >= 3 ? L"(\"" + w + L"\" OR \"" + w + L"\"*)" : L"\"" + w + L"\"";
    }
    return out;
}

class MemoryStore {
public:
    ~MemoryStore() { Close(); }

    /// Opens (creating if needed) the index at a UTF-8 path. Cheap; safe to call again.
    bool Open(const std::string& path) {
        if (db_) return true;
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            Close();
            return false;
        }
        sqlite3_busy_timeout(db_, 2000);
        Exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
        bool ok = Exec(
            "CREATE TABLE IF NOT EXISTS docs(id INTEGER PRIMARY KEY, url TEXT UNIQUE NOT NULL, title TEXT,"
            " site TEXT, visited INTEGER, words INTEGER);"
            "CREATE INDEX IF NOT EXISTS docs_visited ON docs(visited);"
            "CREATE VIRTUAL TABLE IF NOT EXISTS fts USING fts5(title, body,"
            " tokenize='porter unicode61 remove_diacritics 2', prefix='2 3');");
        if (!ok) Close();
        return ok;
    }

    void Close() {
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
    }

    bool IsOpen() const { return db_ != nullptr; }

    /// Remembers (or refreshes) a page. Revisits replace the old text and move it to "now".
    bool Add(const std::wstring& url, const std::wstring& title, const std::wstring& site,
             const std::wstring& text, long long visited, int words) {
        if (!db_) return false;
        std::string u = WideToUtf8(url), t = WideToUtf8(title), s = WideToUtf8(site), b = WideToUtf8(text);
        Exec("BEGIN");
        long long id = -1;
        if (sqlite3_stmt* st = Prepare("SELECT id FROM docs WHERE url=?")) {
            sqlite3_bind_text(st, 1, u.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        bool ok = true;
        if (id >= 0) {
            ok = Run("UPDATE docs SET title=?, site=?, visited=?, words=? WHERE id=?", {t, s}, {visited, words, id}) &&
                 Run("DELETE FROM fts WHERE rowid=?", {}, {id});
        } else {
            ok = Run("INSERT INTO docs(url, title, site, visited, words) VALUES(?,?,?,?,?)", {u, t, s}, {visited, words});
            id = sqlite3_last_insert_rowid(db_);
        }
        if (ok) {
            sqlite3_stmt* st = Prepare("INSERT INTO fts(rowid, title, body) VALUES(?,?,?)");
            ok = st != nullptr;
            if (st) {
                sqlite3_bind_int64(st, 1, id);
                sqlite3_bind_text(st, 2, t.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(st, 3, b.c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(st) == SQLITE_DONE;
                sqlite3_finalize(st);
            }
        }
        Exec(ok ? "COMMIT" : "ROLLBACK");
        return ok;
    }

    /// Best matches for free text, most relevant first.
    std::vector<MemoryHit> Search(const std::wstring& query, int limit) {
        std::vector<MemoryHit> hits;
        std::string fts = WideToUtf8(BuildFtsQuery(query));
        if (!db_ || fts.empty()) return hits;
        sqlite3_stmt* st = Prepare(
            "SELECT d.url, d.title, d.site, d.visited, snippet(fts, 1, char(2), char(3), '\xE2\x80\xA6', 14)"
            " FROM fts JOIN docs d ON d.id = fts.rowid WHERE fts MATCH ?"
            " ORDER BY bm25(fts, 4.0, 1.0) LIMIT ?");
        if (!st) return hits;
        sqlite3_bind_text(st, 1, fts.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 2, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            MemoryHit h;
            h.url = Col(st, 0);
            h.title = Col(st, 1);
            h.site = Col(st, 2);
            h.visited = sqlite3_column_int64(st, 3);
            h.snippet = Col(st, 4);
            hits.push_back(std::move(h));
        }
        sqlite3_finalize(st);
        return hits;
    }

    /// The passages most relevant to a question, for answering it from what the user has
    /// read. Unlike Search, a page need not contain every word — but at least half of the
    /// question's terms, so an unrelated page is never offered as a source.
    std::vector<MemoryPassage> Passages(const std::wstring& question, size_t maxPages, size_t maxChars) {
        std::vector<MemoryPassage> out;
        std::vector<std::wstring> terms = QuestionTerms(question);
        if (!db_ || terms.empty()) return out;
        std::wstring fts;
        for (auto& w : terms) {
            if (!fts.empty()) fts += L" OR ";
            fts += L"\"" + w + L"\"";
            if (w.size() >= 4) fts += L" OR \"" + w + L"\"*";
        }
        // How much each term says about a page: one found on every remembered page says little.
        std::vector<double> weight;
        const double total = static_cast<double>(Count());
        if (sqlite3_stmt* n = Prepare("SELECT count(*) FROM fts WHERE fts MATCH ?")) {
            for (auto& w : terms) {
                std::string m = WideToUtf8(L"\"" + w + L"\"" + (w.size() >= 4 ? L"*" : L""));
                sqlite3_reset(n);
                sqlite3_bind_text(n, 1, m.c_str(), -1, SQLITE_TRANSIENT);
                double with = sqlite3_step(n) == SQLITE_ROW ? sqlite3_column_double(n, 0) : 0;
                weight.push_back(std::log(1 + total / std::max(with, 1.0)));
            }
            sqlite3_finalize(n);
        }
        weight.resize(terms.size(), 1.0);
        std::vector<double> scores;
        double top = 0;
        sqlite3_stmt* st = Prepare(
            "SELECT d.url, d.title, d.site, d.visited, fts.body FROM fts JOIN docs d ON d.id = fts.rowid"
            " WHERE fts MATCH ? ORDER BY bm25(fts, 4.0, 1.0) LIMIT 16");
        if (!st) return out;
        std::string q8 = WideToUtf8(fts);
        sqlite3_bind_text(st, 1, q8.c_str(), -1, SQLITE_TRANSIENT);
        while (out.size() < maxPages && sqlite3_step(st) == SQLITE_ROW) {
            MemoryPassage p;
            p.url = Col(st, 0);
            p.title = Col(st, 1);
            p.site = Col(st, 2);
            p.visited = sqlite3_column_int64(st, 3);
            std::vector<bool> has(terms.size());
            if (!BestWindow(Col(st, 4), p.title, terms, maxChars, p.text, has)) continue;
            double score = 0;
            for (size_t i = 0; i < terms.size(); i++) if (has[i]) score += weight[i];
            top = std::max(top, score);
            scores.push_back(score);
            out.push_back(std::move(p));
        }
        sqlite3_finalize(st);
        // A page that only shares the question's everyday words gives the model something to be
        // wrong about: keep those that come near the best one.
        for (size_t i = out.size(); i-- > 0;)
            if (scores[i] < top * 0.55) out.erase(out.begin() + i);
        return out;
    }

    void Forget(const std::wstring& url) {
        long long id = IdFor(WideToUtf8(url));
        if (id < 0) return;
        Run("DELETE FROM fts WHERE rowid=?", {}, {id});
        Run("DELETE FROM docs WHERE id=?", {}, {id});
    }

    /// Forgets every page whose site is `host` or a subdomain of it.
    void ForgetSite(const std::wstring& host) {
        std::string h = WideToUtf8(host), sub = "%." + h;
        const char* where = "url LIKE 'http://' || ?1 || '/%' OR url LIKE 'https://' || ?1 || '/%'"
                            " OR url LIKE 'http://' || ?2 || '/%' OR url LIKE 'https://' || ?2 || '/%'";
        Run((std::string("DELETE FROM fts WHERE rowid IN (SELECT id FROM docs WHERE ") + where + ")").c_str(), {h, sub}, {});
        Run((std::string("DELETE FROM docs WHERE ") + where).c_str(), {h, sub}, {});
    }

    void Clear() {
        if (!db_) return;
        Exec("DELETE FROM fts; DELETE FROM docs;");
        Exec("VACUUM");
    }

    long long Count() {
        long long n = 0;
        if (sqlite3_stmt* st = Prepare("SELECT count(*) FROM docs")) {
            if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        return n;
    }

    /// Keeps only the `maxDocs` most recently visited pages.
    void Prune(long long maxDocs) {
        if (Count() <= maxDocs) return;
        const char* old = "SELECT id FROM docs ORDER BY visited DESC LIMIT -1 OFFSET ?";
        Run((std::string("DELETE FROM fts WHERE rowid IN (") + old + ")").c_str(), {}, {maxDocs});
        Run((std::string("DELETE FROM docs WHERE id IN (") + old + ")").c_str(), {}, {maxDocs});
    }

private:
    sqlite3* db_ = nullptr;

    bool Exec(const char* sql) { return db_ && sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

    sqlite3_stmt* Prepare(const char* sql) {
        sqlite3_stmt* st = nullptr;
        if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) return nullptr;
        return st;
    }

    /// Runs a statement binding the text parameters first, then the integers.
    bool Run(const char* sql, std::initializer_list<std::string> texts, std::initializer_list<long long> ints) {
        sqlite3_stmt* st = Prepare(sql);
        if (!st) return false;
        int i = 1;
        for (auto& t : texts) sqlite3_bind_text(st, i++, t.c_str(), -1, SQLITE_TRANSIENT);
        for (long long v : ints) sqlite3_bind_int64(st, i++, v);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE || rc == SQLITE_ROW;
    }

    long long IdFor(const std::string& url) {
        long long id = -1;
        if (sqlite3_stmt* st = Prepare("SELECT id FROM docs WHERE url=?")) {
            sqlite3_bind_text(st, 1, url.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        return id;
    }

    /// Picks the stretch of `body` (up to maxChars, starting at a sentence or line) holding
    /// the most different terms. `has` gets the terms in it or in the title.
    /// False if the page covers fewer than half of them.
    static bool BestWindow(const std::wstring& body, const std::wstring& title, const std::vector<std::wstring>& terms,
                           size_t maxChars, std::wstring& out, std::vector<bool>& has) {
        auto lower = [](std::wstring s) {
            for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
            return s;
        };
        std::wstring text = lower(body), head = lower(title);
        struct Hit { size_t at, term; };
        std::vector<Hit> hits;
        std::vector<bool> inTitle(terms.size());
        size_t covered = 0;
        for (size_t t = 0; t < terms.size(); t++) {
            // A light stem, so "tides" in the question finds "tide" and "tidal" finds "tidally".
            std::wstring w = terms[t];
            for (auto suffix : {L"ing", L"ies", L"ed", L"es", L"s"}) {
                size_t n = wcslen(suffix);
                if (w.size() >= n + 3 && w.compare(w.size() - n, n, suffix) == 0) { w.resize(w.size() - n); break; }
            }
            auto find = [&](const std::wstring& s, size_t from) { // at the start of a word
                for (size_t i = s.find(w, from); i != std::wstring::npos; i = s.find(w, i + 1))
                    if (i == 0 || !iswalnum(s[i - 1]) || w[0] > 0x2E7F) return i;
                return std::wstring::npos;
            };
            size_t before = hits.size();
            for (size_t i = find(text, 0); i != std::wstring::npos && hits.size() - before < 200; i = find(text, i + 1))
                hits.push_back({i, t});
            inTitle[t] = find(head, 0) != std::wstring::npos;
            if (hits.size() > before || inTitle[t]) covered++;
        }
        if (covered * 2 < terms.size()) return false;
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.at < b.at; });
        size_t start = 0, best = 0;
        const size_t lead = 160; // context kept before the first hit
        for (size_t i = 0; i < hits.size(); i++) {
            std::vector<bool> seen(terms.size());
            size_t distinct = 0, n = 0;
            for (size_t j = i; j < hits.size() && hits[j].at < hits[i].at + maxChars - lead; j++, n++)
                if (!seen[hits[j].term]) { seen[hits[j].term] = true; distinct++; }
            size_t score = distinct * 1000 + std::min<size_t>(n, 999);
            if (score > best) { best = score; start = hits[i].at; has = seen; }
        }
        for (size_t t = 0; t < terms.size(); t++) if (inTitle[t]) has[t] = true;
        size_t from = start > lead ? start - lead : 0;
        if (from > 0) { // move up to the start of a sentence, or failing that a word
            size_t s = body.find_first_of(L".!?\n", from);
            if (s != std::wstring::npos && s < start) from = s + 1;
            else if ((s = body.find(L' ', from)) != std::wstring::npos && s < start) from = s + 1;
        }
        while (from < body.size() && iswspace(body[from])) from++;
        size_t len = std::min(maxChars, body.size() - from);
        if (from + len < body.size()) {
            size_t sp = body.rfind(L' ', from + len);
            if (sp != std::wstring::npos && sp > from) len = sp - from;
        }
        out = body.substr(from, len);
        return true;
    }

    static std::wstring Col(sqlite3_stmt* st, int i) {
        const unsigned char* p = sqlite3_column_text(st, i);
        return Utf8ToWideStr(p ? reinterpret_cast<const char*>(p) : "");
    }
};

} // namespace minima
