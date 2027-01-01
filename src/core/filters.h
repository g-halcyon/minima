// filters.h — Minima's content blocker: reads EasyList-format filter lists (EasyList,
// EasyPrivacy, …) and answers two questions — "should this request be blocked?" and "which
// page elements should be hidden?". Pure std C++17 (part of the "core" per PORTING.md): the
// shells download the lists, feed requests in, and inject the returned CSS.
//
// Supported: ||host anchors, | anchors, * and ^ wildcards, @@ exceptions, resource types,
// third-party, domain=, important, popup, document/generichide/elemhide exceptions, and
// plain element hiding (##, #@#, including "google.*" domains).
// Deliberately skipped rather than half-applied: regular-expression rules, header/CSP
// modifiers, and procedural (#?#) selectors.
//
// Lookups are indexed by hostname or by a distinctive word in the rule, so a request is
// compared with a handful of the ~80,000 network rules instead of all of them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace minima {

// ---- Hostnames ----------------------------------------------------------------------

/// Length of the public suffix at the end of `host` ("com" in example.com, "co.uk" in
/// example.co.uk). An approximation of the Public Suffix List: two-letter country codes
/// preceded by a registry-style label count as one suffix.
inline size_t PublicSuffixLen(std::string_view host) {
    size_t last = host.rfind('.');
    if (last == std::string_view::npos) return host.size();
    size_t tld = host.size() - last - 1;
    if (tld == 2 && last > 0) {
        size_t prev = host.rfind('.', last - 1);
        std::string_view label = host.substr(prev == std::string_view::npos ? 0 : prev + 1,
                                             last - (prev == std::string_view::npos ? 0 : prev + 1));
        static const char* const kRegistry[] = {"co", "com", "net", "org", "gov", "edu", "ac", "or", "ne", "go", "gob", "nic"};
        for (auto r : kRegistry)
            if (label == r && prev != std::string_view::npos) return host.size() - prev - 1;
    }
    return tld;
}

/// The part of a hostname one organisation registers: "example.co.uk" for a.b.example.co.uk.
inline std::string_view RegistrableDomain(std::string_view host) {
    size_t suffix = PublicSuffixLen(host);
    if (suffix >= host.size()) return host;
    size_t dot = host.size() - suffix - 1;
    if (host.find_first_not_of("0123456789.") == std::string_view::npos) return host; // IPv4
    size_t prev = dot == 0 ? std::string_view::npos : host.rfind('.', dot - 1);
    return prev == std::string_view::npos ? host : host.substr(prev + 1);
}

/// `host` is `domain` or a subdomain of it. `domain` may end in ".*" (any public suffix).
inline bool HostMatches(std::string_view host, std::string_view domain) {
    if (domain.size() > 2 && domain.substr(domain.size() - 2) == ".*") {
        size_t suffix = PublicSuffixLen(host);
        if (suffix + 1 >= host.size()) return false;
        host = host.substr(0, host.size() - suffix - 1);
        domain = domain.substr(0, domain.size() - 2);
    }
    if (domain.empty() || host.size() < domain.size()) return false;
    if (host.compare(host.size() - domain.size(), domain.size(), domain) != 0) return false;
    return host.size() == domain.size() || host[host.size() - domain.size() - 1] == '.';
}

/// Hostname inside a URL (no port or credentials); `pos` receives its offset.
inline std::string_view UrlHost(std::string_view url, size_t* pos = nullptr) {
    size_t s = url.find("://");
    if (s == std::string_view::npos) return {};
    s += 3;
    size_t e = url.find_first_of("/?#", s);
    if (e == std::string_view::npos) e = url.size();
    size_t at = url.substr(s, e - s).rfind('@');
    if (at != std::string_view::npos) s += at + 1;
    size_t colon = url.substr(s, e - s).find(':');
    if (colon != std::string_view::npos && url[s] != '[') e = s + colon;
    if (pos) *pos = s;
    return url.substr(s, e - s);
}

// ---- The engine -----------------------------------------------------------------------

class FilterEngine {
public:
    enum Type : uint32_t {
        kScript = 1, kImage = 2, kStylesheet = 4, kXhr = 8, kSubdocument = 16, kWebSocket = 32,
        kFont = 64, kMedia = 128, kPing = 256, kObject = 512, kOther = 1024,
        kPopup = 2048,
        // Page-level exceptions ("@@||site^$document" / "$generichide" / "$elemhide").
        kDocument = 4096, kGenericHide = 8192, kElemHide = 16384,
        kAllRequests = 2047,
    };

    /// Adds a list's text. Call Build() once after the last one.
    void AddList(const std::string& list) {
        size_t base = text_.size();
        text_ += list;
        text_ += '\n';
        size_t i = base;
        while (i < text_.size()) {
            size_t e = text_.find('\n', i);
            size_t end = e;
            while (end > i && (text_[end - 1] == '\r' || text_[end - 1] == ' ')) end--;
            if (end > i && text_[i] != '!' && text_[i] != '[') ParseLine(i, end - i);
            i = e + 1;
        }
    }

    void Build() {
        BuildIndex(block_, blockIdx_);
        BuildIndex(allow_, allowIdx_);
        SortByKey(specific_);
        SortByKey(genericKeyed_);
        SortByKey(unhide_);
    }

    size_t NetworkRules() const { return block_.size() + allow_.size(); }
    size_t HidingRules() const { return hidingRules_; }

    /// Should a request of `type` made by a page on `pageHost` be blocked? `url` and
    /// `pageHost` must be lowercase.
    bool ShouldBlock(std::string_view url, uint32_t type, std::string_view pageHost) const {
        Request r = MakeRequest(url, type, pageHost);
        if (r.host.empty() || !Find(block_, blockIdx_, r, false)) return false;
        if (!Find(allow_, allowIdx_, r, false)) return true;
        return Find(block_, blockIdx_, r, true); // $important beats exceptions
    }

    /// True if the lists exempt this page from `what` (kDocument = all blocking, kElemHide,
    /// kGenericHide).
    bool PageExempt(std::string_view pageUrl, uint32_t what) const {
        Request r = MakeRequest(pageUrl, what, UrlHost(pageUrl));
        return !r.host.empty() && Find(allow_, allowIdx_, r, false);
    }

    /// Selectors to hide as soon as a page starts loading: those written for its site, plus
    /// (unless exempt) the generic ones that aren't tied to one class or id.
    std::vector<std::string> SelectorsForPage(const std::string& pageUrl) const {
        std::vector<std::string> out;
        if (PageExempt(pageUrl, kDocument) || PageExempt(pageUrl, kElemHide)) return out;
        std::string_view host = UrlHost(pageUrl);
        if (host.empty()) return out;
        auto shown = Unhidden(host);
        std::unordered_set<std::string_view> seen;
        ForEachHostKey(host, [&](uint32_t key) {
            auto range = Range(specific_, key);
            for (auto it = range.first; it != range.second; ++it) Emit(View(*it), shown, seen, out);
        });
        if (!PageExempt(pageUrl, kGenericHide))
            for (auto& s : genericAlways_) Emit(View(s), shown, seen, out);
        return out;
    }

    /// Generic selectors that apply to a page containing these `.class` / `#id` names
    /// (newline-separated). Sending only these keeps the injected stylesheet small: the
    /// lists carry ~13,000 generic selectors and a page needs a few at most.
    std::vector<std::string> SelectorsForNames(const std::string& pageUrl, std::string_view names) const {
        std::vector<std::string> out;
        if (PageExempt(pageUrl, kDocument) || PageExempt(pageUrl, kElemHide) || PageExempt(pageUrl, kGenericHide))
            return out;
        auto shown = Unhidden(UrlHost(pageUrl));
        std::unordered_set<std::string_view> seen;
        size_t i = 0;
        while (i < names.size()) {
            size_t e = names.find('\n', i);
            if (e == std::string_view::npos) e = names.size();
            std::string_view name = names.substr(i, e - i);
            if (name.size() > 1) {
                auto range = Range(genericKeyed_, Hash(name));
                for (auto it = range.first; it != range.second; ++it) {
                    std::string_view sel = View(*it);
                    if (sel.substr(0, name.size()) == name) Emit(sel, shown, seen, out);
                }
            }
            i = e + 1;
        }
        return out;
    }

private:
    enum Flag : uint8_t { kThirdParty = 1, kFirstParty = 2, kImportant = 4, kHostAnchor = 8, kStartAnchor = 16, kEndAnchor = 32 };

    struct Rule {
        uint32_t pat, dom;     // offsets into text_: the pattern (anchors stripped) and domain= list
        uint16_t patLen, hostLen; // hostLen > 0: "||host" is complete, and indexed by it
        uint32_t domLen;
        uint32_t types;
        uint8_t flags;
    };
    struct Sel { uint32_t key, off; uint16_t len; };
    struct Index {
        std::vector<std::pair<uint32_t, uint32_t>> byHost, byWord; // (hash, rule), sorted
        std::vector<uint32_t> loose;                               // rules with no usable word
    };
    struct Request {
        std::string_view url, host, pageHost;
        size_t hostPos = 0;
        uint32_t type = 0;
        bool thirdParty = false;
    };

    std::string text_;
    std::vector<Rule> block_, allow_;
    Index blockIdx_, allowIdx_;
    std::vector<Sel> specific_, genericKeyed_, unhide_; // keyed by hash of host / name / host
    std::vector<Sel> genericAlways_;
    size_t hidingRules_ = 0;

    static uint32_t Hash(std::string_view s) { // FNV-1a
        uint32_t h = 2166136261u;
        for (unsigned char c : s) h = (h ^ c) * 16777619u;
        return h;
    }
    static bool IsWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '%'; }
    /// What ^ matches: anything but letters, digits and _ - . %
    static bool IsSeparator(char c) {
        return !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '%' ||
                 static_cast<unsigned char>(c) >= 0x80);
    }
    std::string_view View(const Sel& s) const { return std::string_view(text_).substr(s.off, s.len); }

    static void SortByKey(std::vector<Sel>& v) {
        std::sort(v.begin(), v.end(), [](const Sel& a, const Sel& b) { return a.key < b.key; });
        v.shrink_to_fit();
    }
    static std::pair<std::vector<Sel>::const_iterator, std::vector<Sel>::const_iterator>
    Range(const std::vector<Sel>& v, uint32_t key) {
        auto lo = std::lower_bound(v.begin(), v.end(), key, [](const Sel& s, uint32_t k) { return s.key < k; });
        auto hi = lo;
        while (hi != v.end() && hi->key == key) ++hi;
        return {lo, hi};
    }

    /// Calls fn with the key of the host, each parent domain, and their "name.*" forms.
    template <class Fn>
    static void ForEachHostKey(std::string_view host, Fn fn) {
        size_t suffix = PublicSuffixLen(host);
        std::string_view base = suffix + 1 < host.size() ? host.substr(0, host.size() - suffix - 1) : std::string_view{};
        for (std::string_view h = host;;) {
            fn(Hash(h));
            size_t dot = h.find('.');
            if (dot == std::string_view::npos) break;
            h = h.substr(dot + 1);
        }
        while (!base.empty()) {
            fn(Hash(std::string(base) + ".*"));
            size_t dot = base.find('.');
            if (dot == std::string_view::npos) break;
            base = base.substr(dot + 1);
        }
    }

    std::unordered_set<std::string_view> Unhidden(std::string_view host) const {
        std::unordered_set<std::string_view> out;
        ForEachHostKey(host, [&](uint32_t key) {
            auto range = Range(unhide_, key);
            for (auto it = range.first; it != range.second; ++it) out.insert(View(*it));
        });
        return out;
    }

    static void Emit(std::string_view sel, const std::unordered_set<std::string_view>& shown,
                     std::unordered_set<std::string_view>& seen, std::vector<std::string>& out) {
        if (!shown.count(sel) && seen.insert(sel).second) out.emplace_back(sel);
    }

    // ---- Parsing ----

    void ParseLine(size_t off, size_t len) {
        std::string_view line = std::string_view(text_).substr(off, len);
        for (size_t h = line.find('#'); h != std::string_view::npos && h + 1 < len; h = line.find('#', h + 1)) {
            if (line.substr(h, 2) == "##") { ParseHiding(off, line.substr(0, h), h + 2, len, false); return; }
            if (line.substr(h, 3) == "#@#") { ParseHiding(off, line.substr(0, h), h + 3, len, true); return; }
            if (line.substr(h, 3) == "#?#" || line.substr(h, 3) == "#$#" || line.substr(h, 3) == "#%#" ||
                line.substr(h, 4) == "#@?#" || line.substr(h, 4) == "#@$#")
                return;
        }
        ParseNetwork(off, len);
    }

    void ParseHiding(size_t off, std::string_view domains, size_t selStart, size_t len, bool exception) {
        std::string_view sel = std::string_view(text_).substr(off + selStart, len - selStart);
        if (sel.empty() || sel.size() > 2000 || sel[0] == '^' || sel[0] == '+') return;
        if (sel.find_first_of("{}") != std::string_view::npos || sel.find("/*") != std::string_view::npos) return;
        static const char* const kProcedural[] = {":-abp-", ":has-text(", ":matches-", ":xpath(", ":upward(",
                                                  ":remove(", ":style(", ":contains(", ":min-text-length("};
        for (auto p : kProcedural)
            if (sel.find(p) != std::string_view::npos) return;
        uint32_t so = static_cast<uint32_t>(off + selStart);
        uint16_t sl = static_cast<uint16_t>(sel.size());
        bool positive = false;
        size_t i = 0;
        while (i < domains.size()) {
            size_t e = domains.find(',', i);
            if (e == std::string_view::npos) e = domains.size();
            std::string d(domains.substr(i, e - i));
            for (char& c : d)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (!d.empty()) {
                if (d[0] == '~') {
                    if (!exception) unhide_.push_back({Hash(std::string_view(d).substr(1)), so, sl});
                } else {
                    positive = true;
                    (exception ? unhide_ : specific_).push_back({Hash(d), so, sl});
                }
            }
            i = e + 1;
        }
        hidingRules_++;
        if (positive || exception) return;
        if (sel[0] == '.' || sel[0] == '#') {
            size_t n = 1;
            while (n < sel.size() && (isalnum(static_cast<unsigned char>(sel[n])) || sel[n] == '-' || sel[n] == '_')) n++;
            if (n > 1 && (n == sel.size() || sel[n] != '\\') && sel.find(',') == std::string_view::npos) {
                genericKeyed_.push_back({Hash(sel.substr(0, n)), so, sl});
                return;
            }
        }
        genericAlways_.push_back({0, so, sl});
    }

    void ParseNetwork(size_t off, size_t len) {
        for (size_t i = off; i < off + len; i++)
            if (text_[i] >= 'A' && text_[i] <= 'Z') text_[i] = static_cast<char>(text_[i] + 32);
        std::string_view line = std::string_view(text_).substr(off, len);
        bool exception = line.substr(0, 2) == "@@";
        if (exception) { off += 2; line = line.substr(2); }

        Rule r{};
        size_t dollar = line.rfind('$');
        // "$" also occurs inside URLs; it only starts options when option-like text follows.
        if (dollar != std::string_view::npos && dollar + 1 < line.size() &&
            (line[dollar + 1] == '~' || (line[dollar + 1] >= 'a' && line[dollar + 1] <= 'z'))) {
            if (!ParseOptions(off + dollar + 1, line.substr(dollar + 1), exception, r)) return;
            line = line.substr(0, dollar);
        } else {
            r.types = kAllRequests;
        }
        if (line.size() > 1 && line.front() == '/' && line.back() == '/') return; // regular expression
        size_t start = off;
        if (line.substr(0, 2) == "||") { r.flags |= kHostAnchor; line = line.substr(2); start += 2; }
        else if (!line.empty() && line[0] == '|') { r.flags |= kStartAnchor; line = line.substr(1); start++; }
        if (!line.empty() && line.back() == '|') { r.flags |= kEndAnchor; line = line.substr(0, line.size() - 1); }
        if (!(r.flags & (kHostAnchor | kStartAnchor)))
            while (!line.empty() && line[0] == '*') { line = line.substr(1); start++; }
        if (!(r.flags & kEndAnchor))
            while (!line.empty() && line.back() == '*') line = line.substr(0, line.size() - 1);
        if (line.size() > 4000) return;
        if (line.empty() && r.domLen == 0 && r.types == kAllRequests) return; // would match everything
        r.pat = static_cast<uint32_t>(start);
        r.patLen = static_cast<uint16_t>(line.size());
        if (r.flags & kHostAnchor) {
            size_t n = 0;
            while (n < line.size() && ((line[n] >= 'a' && line[n] <= 'z') || (line[n] >= '0' && line[n] <= '9') ||
                                       line[n] == '.' || line[n] == '-' || line[n] == '_'))
                n++;
            bool complete = n < line.size() ? (line[n] == '^' || line[n] == '/' || line[n] == ':' || line[n] == '?')
                                            : (r.flags & kEndAnchor) != 0;
            if (n > 0 && complete) r.hostLen = static_cast<uint16_t>(n);
        }
        (exception ? allow_ : block_).push_back(r);
    }

    /// Returns false if the rule uses a modifier we don't implement (the rule is dropped).
    bool ParseOptions(size_t off, std::string_view opts, bool exception, Rule& r) const {
        uint32_t include = 0, exclude = 0;
        size_t i = 0;
        while (i < opts.size()) {
            size_t e = opts.find(',', i);
            if (e == std::string_view::npos) e = opts.size();
            std::string_view o = opts.substr(i, e - i);
            size_t at = i;
            i = e + 1;
            bool neg = !o.empty() && o[0] == '~';
            if (neg) o = o.substr(1);
            size_t eq = o.find('=');
            std::string_view name = o.substr(0, eq);
            if (name == "domain" && eq != std::string_view::npos && !neg) {
                r.dom = static_cast<uint32_t>(off + at + eq + 1);
                r.domLen = static_cast<uint32_t>(o.size() - eq - 1);
                continue;
            }
            if (name == "third-party" || name == "3p") { r.flags |= neg ? kFirstParty : kThirdParty; continue; }
            if (name == "first-party" || name == "1p") { r.flags |= neg ? kThirdParty : kFirstParty; continue; }
            if (name == "important") { r.flags |= kImportant; continue; }
            if (name == "match-case" || name == "_") continue;
            // "Block and substitute a stub": blocking is the part we can do.
            if ((name == "redirect" || name == "rewrite") && !exception) continue;
            static const struct { const char* name; uint32_t type; } kTypes[] = {
                {"script", kScript}, {"image", kImage}, {"stylesheet", kStylesheet}, {"css", kStylesheet},
                {"xmlhttprequest", kXhr}, {"xhr", kXhr}, {"subdocument", kSubdocument}, {"frame", kSubdocument},
                {"websocket", kWebSocket}, {"font", kFont}, {"media", kMedia}, {"ping", kPing}, {"object", kObject},
                {"other", kOther}, {"popup", kPopup}, {"document", kDocument}, {"doc", kDocument},
                {"generichide", kGenericHide}, {"ghide", kGenericHide}, {"elemhide", kElemHide}, {"ehide", kElemHide}};
            uint32_t type = 0;
            for (auto& t : kTypes)
                if (name == t.name) type = t.type;
            if (!type) return false;
            (neg ? exclude : include) |= type;
        }
        // Blocking rules never apply to the page the user asked to open, only to what it loads.
        if (!exception && include) {
            include &= ~static_cast<uint32_t>(kDocument | kGenericHide | kElemHide);
            if (!include) return false;
        }
        r.types = include ? include : (kAllRequests & ~exclude);
        return r.types != 0;
    }

    // ---- Indexing ----

    /// Calls fn(hash) for each word of a rule that must appear, whole, in any URL it matches.
    template <class Fn>
    void ForEachRuleWord(const Rule& r, Fn fn) const {
        std::string_view p = std::string_view(text_).substr(r.pat, r.patLen);
        size_t i = 0;
        while (i < p.size()) {
            if (!IsWordChar(p[i])) { i++; continue; }
            size_t s = i;
            while (i < p.size() && IsWordChar(p[i])) i++;
            bool left = s > 0 ? p[s - 1] != '*' : (r.flags & (kHostAnchor | kStartAnchor)) != 0;
            bool right = i < p.size() ? p[i] != '*' : (r.flags & kEndAnchor) != 0;
            if (left && right && i - s >= 2) fn(Hash(p.substr(s, i - s)));
        }
    }

    void BuildIndex(const std::vector<Rule>& rules, Index& idx) {
        std::unordered_map<uint32_t, uint32_t> count;
        for (auto& r : rules)
            if (!r.hostLen) ForEachRuleWord(r, [&](uint32_t h) { count[h]++; });
        // Words in nearly every URL: indexing under them would be no index at all.
        for (auto w : {"http", "https", "www", "com", "net", "org"}) count[Hash(w)] += 1000000;
        for (uint32_t n = 0; n < rules.size(); n++) {
            const Rule& r = rules[n];
            if (r.hostLen) {
                idx.byHost.emplace_back(Hash(std::string_view(text_).substr(r.pat, r.hostLen)), n);
                continue;
            }
            uint32_t best = 0, bestCount = UINT32_MAX;
            ForEachRuleWord(r, [&](uint32_t h) {
                uint32_t c = count[h];
                if (c < bestCount) { bestCount = c; best = h; }
            });
            if (bestCount < 1000000) idx.byWord.emplace_back(best, n);
            else idx.loose.push_back(n);
        }
        std::sort(idx.byHost.begin(), idx.byHost.end());
        std::sort(idx.byWord.begin(), idx.byWord.end());
    }

    // ---- Matching ----

    static Request MakeRequest(std::string_view url, uint32_t type, std::string_view pageHost) {
        Request r;
        r.url = url.substr(0, url.find('#'));
        r.host = UrlHost(r.url, &r.hostPos);
        r.pageHost = pageHost;
        r.type = type;
        r.thirdParty = RegistrableDomain(r.host) != RegistrableDomain(pageHost);
        return r;
    }

    bool Find(const std::vector<Rule>& rules, const Index& idx, const Request& r, bool importantOnly) const {
        auto test = [&](uint32_t n, size_t hostAt) {
            const Rule& rule = rules[n];
            return (!importantOnly || (rule.flags & kImportant)) && Matches(rule, r, hostAt);
        };
        auto probe = [&](const std::vector<std::pair<uint32_t, uint32_t>>& v, uint32_t key, size_t hostAt) {
            for (auto it = std::lower_bound(v.begin(), v.end(), std::make_pair(key, 0u)); it != v.end() && it->first == key; ++it)
                if (test(it->second, hostAt)) return true;
            return false;
        };
        for (size_t at = 0;;) { // the host, then each parent domain
            if (probe(idx.byHost, Hash(r.host.substr(at)), r.hostPos + at)) return true;
            size_t dot = r.host.find('.', at);
            if (dot == std::string_view::npos) break;
            at = dot + 1;
        }
        for (size_t i = 0; i < r.url.size();) {
            if (!IsWordChar(r.url[i])) { i++; continue; }
            size_t s = i;
            while (i < r.url.size() && IsWordChar(r.url[i])) i++;
            if (i - s >= 2 && probe(idx.byWord, Hash(r.url.substr(s, i - s)), 0)) return true;
        }
        for (uint32_t n : idx.loose)
            if (test(n, 0)) return true;
        return false;
    }

    bool Matches(const Rule& rule, const Request& r, size_t hostAt) const {
        if (!(rule.types & r.type)) return false;
        if ((rule.flags & kThirdParty) && !r.thirdParty) return false;
        if ((rule.flags & kFirstParty) && r.thirdParty) return false;
        std::string_view p = std::string_view(text_).substr(rule.pat, rule.patLen);
        bool endAnchor = (rule.flags & kEndAnchor) != 0;
        bool hit = false;
        if (rule.hostLen) {
            hit = MatchAt(p, r.url, hostAt, endAnchor);
        } else if (rule.flags & kHostAnchor) {
            for (size_t at = 0; !hit;) {
                hit = MatchAt(p, r.url, r.hostPos + at, endAnchor);
                size_t dot = r.host.find('.', at);
                if (dot == std::string_view::npos) break;
                at = dot + 1;
            }
        } else if (rule.flags & kStartAnchor) {
            hit = MatchAt(p, r.url, 0, endAnchor);
        } else {
            hit = MatchFrom(p, r.url, 0, endAnchor);
        }
        return hit && DomainApplies(rule, r.pageHost);
    }

    bool DomainApplies(const Rule& rule, std::string_view host) const {
        if (!rule.domLen) return true;
        std::string_view list = std::string_view(text_).substr(rule.dom, rule.domLen);
        bool anyPositive = false, matched = false;
        size_t i = 0;
        while (i < list.size()) {
            size_t e = list.find('|', i);
            if (e == std::string_view::npos) e = list.size();
            std::string_view d = list.substr(i, e - i);
            i = e + 1;
            if (d.empty()) continue;
            if (d[0] == '~') {
                if (HostMatches(host, d.substr(1))) return false;
            } else {
                anyPositive = true;
                matched = matched || HostMatches(host, d);
            }
        }
        return matched || !anyPositive;
    }

    /// Matches a wildcard-free piece at url[at]; returns the end offset, or npos. A final ^
    /// also matches the end of the URL.
    static size_t Piece(std::string_view piece, std::string_view url, size_t at) {
        for (size_t i = 0; i < piece.size(); i++) {
            if (at == url.size()) return piece[i] == '^' && i + 1 == piece.size() ? at : std::string_view::npos;
            if (piece[i] == '^' ? !IsSeparator(url[at]) : piece[i] != url[at]) return std::string_view::npos;
            at++;
        }
        return at;
    }

    /// The pattern, starting exactly at url[at].
    static bool MatchAt(std::string_view pat, std::string_view url, size_t at, bool endAnchor) {
        size_t star = pat.find('*');
        size_t end = Piece(pat.substr(0, star), url, at);
        if (end == std::string_view::npos) return false;
        if (star == std::string_view::npos) return !endAnchor || end == url.size();
        return MatchFrom(pat.substr(star + 1), url, end, endAnchor);
    }

    /// The pattern, starting anywhere at or after url[at]. Taking the earliest match of each
    /// piece is enough, except that an end-anchored last piece must reach the end.
    static bool MatchFrom(std::string_view pat, std::string_view url, size_t at, bool endAnchor) {
        for (;;) {
            size_t star = pat.find('*');
            std::string_view piece = pat.substr(0, star);
            bool last = star == std::string_view::npos;
            size_t end = std::string_view::npos;
            for (size_t i = at; i <= url.size(); i++) {
                if (!piece.empty() && piece[0] != '^') {
                    i = url.find(piece[0], i);
                    if (i == std::string_view::npos) return false;
                }
                end = Piece(piece, url, i);
                if (end != std::string_view::npos && (!last || !endAnchor || end == url.size())) break;
                end = std::string_view::npos;
            }
            if (end == std::string_view::npos) return false;
            if (last) return true;
            pat = pat.substr(star + 1);
            at = end;
        }
    }
};

/// Page script: lists the classes and ids in use, one ".name" / "#name" per line, for
/// FilterEngine::SelectorsForNames.
inline const wchar_t* const kCollectNamesJs =
    L"(() => { const s = new Set(); for (const e of document.querySelectorAll('[class],[id]')) {"
    L" if (typeof e.id === 'string' && e.id) s.add('#' + e.id); for (const c of e.classList) s.add('.' + c);"
    L" if (s.size > 20000) break; } return [...s].join('\\n'); })()";

/// Page script hiding `selectorsJson` (a JSON array of selectors). One rule per selector, so
/// one the engine can't parse doesn't take the others with it; a constructed stylesheet, so
/// the page's content-security policy doesn't get in the way.
inline std::wstring HideSelectorsJs(const std::wstring& selectorsJson) {
    return L"(() => { const s = new CSSStyleSheet(); s.replaceSync(" + selectorsJson +
           L".map(x => x + '{display:none!important}').join('\\n'));"
           L" document.adoptedStyleSheets = [...document.adoptedStyleSheets, s]; })()";
}

} // namespace minima
