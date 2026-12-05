#include "plist.h"

#include <cstdlib>
#include <cstring>
#include <map>

namespace hfs {

bool base64Decode(const std::string &s, std::vector<uint8_t> &out)
{
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : s) {
        int v;
        if (ch >= 'A' && ch <= 'Z')
            v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z')
            v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9')
            v = ch - '0' + 52;
        else if (ch == '+')
            v = 62;
        else if (ch == '/')
            v = 63;
        else if (ch == '=' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            continue;
        else
            return false;
        acc = (acc << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t(acc >> bits));
        }
    }
    return true;
}

std::string base64Encode(const uint8_t *p, size_t n, size_t lineLen)
{
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string s;
    size_t col = 0;
    auto put = [&](char c) {
        if (lineLen && col == lineLen) {
            s += '\n';
            col = 0;
        }
        s += c;
        ++col;
    };
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = uint32_t(p[i]) << 16;
        if (i + 1 < n)
            v |= uint32_t(p[i + 1]) << 8;
        if (i + 2 < n)
            v |= p[i + 2];
        put(tbl[(v >> 18) & 63]);
        put(tbl[(v >> 12) & 63]);
        put(i + 1 < n ? tbl[(v >> 6) & 63] : '=');
        put(i + 2 < n ? tbl[v & 63] : '=');
    }
    return s;
}

namespace {

constexpr int kMaxDepth = 64;
constexpr size_t kMaxNodes = 2000000;

class Parser
{
public:
    Parser(const char *p, size_t n) : m_p(p), m_end(p + n) {}

    Status run(std::shared_ptr<PlistNode> &root)
    {
        skipMisc();
        if (m_p >= m_end)
            return fail("no value");
        root = value(0);
        if (!root)
            return fail(m_err.empty() ? "malformed" : m_err);
        return Status::success();
    }

private:
    Status fail(const std::string &why)
    {
        return Status::error(Err::Corrupt, "plist: " + why);
    }

    std::shared_ptr<PlistNode> bad(const std::string &why)
    {
        if (m_err.empty())
            m_err = why;
        return nullptr;
    }

    void skipWs()
    {
        while (m_p < m_end && (*m_p == ' ' || *m_p == '\t' || *m_p == '\r' || *m_p == '\n'))
            ++m_p;
    }

    bool startsWith(const char *s) const
    {
        size_t n = std::strlen(s);
        return size_t(m_end - m_p) >= n && std::memcmp(m_p, s, n) == 0;
    }

    bool skipPast(const char *s)
    {
        size_t n = std::strlen(s);
        for (const char *q = m_p; q + n <= m_end; ++q)
            if (std::memcmp(q, s, n) == 0) {
                m_p = q + n;
                return true;
            }
        m_p = m_end;
        return false;
    }

    // Whitespace, XML declaration, comments, DOCTYPE, <plist> wrapper.
    void skipMisc()
    {
        for (;;) {
            skipWs();
            if (startsWith("<?"))
                skipPast("?>");
            else if (startsWith("<!--"))
                skipPast("-->");
            else if (startsWith("<!"))
                skipPast(">");
            else if (startsWith("<plist") && (m_p + 6 < m_end) &&
                     (m_p[6] == ' ' || m_p[6] == '>' || m_p[6] == '\t' || m_p[6] == '\n'))
                skipPast(">");
            else if (startsWith("</plist>"))
                m_p += 8;
            else
                return;
        }
    }

    struct Tag
    {
        std::string name;
        std::string id, idref;
        bool selfClosing = false;
        bool closing = false;
    };

    bool readTag(Tag &t)
    {
        skipMisc();
        if (m_p >= m_end || *m_p != '<')
            return false;
        ++m_p;
        if (m_p < m_end && *m_p == '/') {
            t.closing = true;
            ++m_p;
        }
        const char *s = m_p;
        while (m_p < m_end && *m_p != '>' && *m_p != '/' && *m_p != ' ' && *m_p != '\t' &&
               *m_p != '\r' && *m_p != '\n')
            ++m_p;
        t.name.assign(s, m_p);
        // attributes
        for (;;) {
            skipWs();
            if (m_p >= m_end)
                return false;
            if (*m_p == '>') {
                ++m_p;
                return !t.name.empty();
            }
            if (*m_p == '/') {
                ++m_p;
                if (m_p >= m_end || *m_p != '>')
                    return false;
                ++m_p;
                t.selfClosing = true;
                return !t.name.empty();
            }
            const char *an = m_p;
            while (m_p < m_end && *m_p != '=' && *m_p != '>' && *m_p != ' ')
                ++m_p;
            std::string attr(an, m_p);
            skipWs();
            if (m_p >= m_end || *m_p != '=')
                return false;
            ++m_p;
            skipWs();
            if (m_p >= m_end || (*m_p != '"' && *m_p != '\''))
                return false;
            const char q = *m_p++;
            const char *vs = m_p;
            while (m_p < m_end && *m_p != q)
                ++m_p;
            if (m_p >= m_end)
                return false;
            std::string val(vs, m_p);
            ++m_p;
            if (attr == "ID")
                t.id = val;
            else if (attr == "IDREF")
                t.idref = val;
        }
    }

    // Text up to "</name>", entities decoded.
    bool readText(const std::string &name, std::string &out)
    {
        const std::string close = "</" + name + ">";
        const char *s = m_p;
        const char *e = nullptr;
        for (const char *q = m_p; q + close.size() <= m_end; ++q)
            if (*q == '<' && std::memcmp(q, close.data(), close.size()) == 0) {
                e = q;
                break;
            }
        if (!e)
            return false;
        m_p = e + close.size();
        out.clear();
        out.reserve(size_t(e - s));
        for (const char *q = s; q < e; ++q) {
            if (*q != '&') {
                out += *q;
                continue;
            }
            const char *semi = static_cast<const char *>(std::memchr(q, ';', size_t(e - q)));
            if (!semi || semi - q > 12) {
                out += *q;
                continue;
            }
            std::string ent(q + 1, semi);
            if (ent == "lt") out += '<';
            else if (ent == "gt") out += '>';
            else if (ent == "amp") out += '&';
            else if (ent == "quot") out += '"';
            else if (ent == "apos") out += '\'';
            else if (!ent.empty() && ent[0] == '#') {
                unsigned long cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')
                                       ? std::strtoul(ent.c_str() + 2, nullptr, 16)
                                       : std::strtoul(ent.c_str() + 1, nullptr, 10);
                // UTF-8 encode
                if (cp < 0x80) out += char(cp);
                else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
                else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
                else if (cp < 0x110000) { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 63)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
            } else {
                out.append(q, semi + 1);
            }
            q = semi;
        }
        return true;
    }

    std::shared_ptr<PlistNode> newNode(PlistNode::Type t)
    {
        if (++m_nodes > kMaxNodes)
            return nullptr;
        auto n = std::make_shared<PlistNode>();
        n->type = t;
        return n;
    }

    std::shared_ptr<PlistNode> finish(const Tag &t, std::shared_ptr<PlistNode> n)
    {
        if (n && !t.id.empty())
            m_ids[t.id] = n; // registered when complete: a reference cannot form a cycle
        return n;
    }

    std::shared_ptr<PlistNode> value(int depth)
    {
        if (depth > kMaxDepth)
            return bad("nested too deep");
        Tag t;
        if (!readTag(t) || t.closing)
            return bad("expected a value");
        if (t.name == "reference") {
            auto it = m_ids.find(t.idref);
            if (it == m_ids.end())
                return bad("unresolved reference " + t.idref);
            if (!t.selfClosing) {
                std::string dummy;
                if (!readText(t.name, dummy))
                    return bad("unterminated reference");
            }
            return it->second;
        }
        if (t.name == "dict") {
            auto n = newNode(PlistNode::Dict);
            if (!n)
                return bad("too many nodes");
            if (t.selfClosing)
                return finish(t, n);
            for (;;) {
                skipMisc();
                if (startsWith("</dict>")) {
                    m_p += 7;
                    return finish(t, n);
                }
                Tag k;
                if (!readTag(k) || k.closing || k.name != "key")
                    return bad("dict: expected <key>");
                std::string key;
                if (!k.selfClosing && !readText("key", key))
                    return bad("unterminated <key>");
                auto v = value(depth + 1);
                if (!v)
                    return nullptr;
                n->dict.emplace_back(std::move(key), std::move(v));
            }
        }
        if (t.name == "array") {
            auto n = newNode(PlistNode::Array);
            if (!n)
                return bad("too many nodes");
            if (t.selfClosing)
                return finish(t, n);
            for (;;) {
                skipMisc();
                if (startsWith("</array>")) {
                    m_p += 8;
                    return finish(t, n);
                }
                auto v = value(depth + 1);
                if (!v)
                    return nullptr;
                n->array.push_back(std::move(v));
            }
        }
        if (t.name == "true" || t.name == "false") {
            auto n = newNode(PlistNode::Bool);
            if (!n)
                return bad("too many nodes");
            n->boolean = t.name == "true";
            if (!t.selfClosing) {
                std::string dummy;
                if (!readText(t.name, dummy))
                    return bad("unterminated <" + t.name + ">");
            }
            return finish(t, n);
        }
        PlistNode::Type ty;
        if (t.name == "string") ty = PlistNode::String;
        else if (t.name == "data") ty = PlistNode::Data;
        else if (t.name == "integer") ty = PlistNode::Integer;
        else if (t.name == "real") ty = PlistNode::Real;
        else if (t.name == "date") ty = PlistNode::Date;
        else
            return bad("unknown element <" + t.name + ">");
        auto n = newNode(ty);
        if (!n)
            return bad("too many nodes");
        std::string text;
        if (!t.selfClosing && !readText(t.name, text))
            return bad("unterminated <" + t.name + ">");
        if (ty == PlistNode::Data) {
            if (!base64Decode(text, n->data))
                return bad("bad base64 in <data>");
        } else if (ty == PlistNode::Integer) {
            n->str = text;
            std::string s = text;
            size_t a = s.find_first_not_of(" \t\r\n");
            size_t b = s.find_last_not_of(" \t\r\n");
            s = a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
            bool neg = !s.empty() && s[0] == '-';
            const char *c = s.c_str() + (neg ? 1 : 0);
            char *endp = nullptr;
            unsigned long long v = (c[0] == '0' && (c[1] == 'x' || c[1] == 'X'))
                                       ? std::strtoull(c + 2, &endp, 16)
                                       : std::strtoull(c, &endp, 10);
            if (s.empty() || !endp || *endp)
                return bad("bad <integer> " + text);
            n->integer = neg ? uint64_t(0) - uint64_t(v) : uint64_t(v);
        } else {
            n->str = std::move(text);
        }
        return finish(t, n);
    }

    const char *m_p, *m_end;
    std::map<std::string, std::shared_ptr<PlistNode>> m_ids;
    size_t m_nodes = 0;
    std::string m_err;
};

} // namespace

const PlistNode *PlistNode::get(const std::string &key) const
{
    if (type != Dict)
        return nullptr;
    for (const auto &kv : dict)
        if (kv.first == key)
            return kv.second.get();
    return nullptr;
}

bool PlistNode::asUInt(uint64_t &v) const
{
    if (type == Integer) {
        v = integer;
        return true;
    }
    if (type != String || str.empty())
        return false;
    const char *c = str.c_str();
    char *e = nullptr;
    unsigned long long x = (c[0] == '0' && (c[1] == 'x' || c[1] == 'X')) ? std::strtoull(c + 2, &e, 16)
                                                                          : std::strtoull(c, &e, 10);
    if (!e || *e)
        return false;
    v = x;
    return true;
}

Status parsePlist(const char *text, size_t len, std::shared_ptr<PlistNode> &root)
{
    Parser p(text, len);
    return p.run(root);
}

std::string plistString(const PlistNode *dict, const char *key)
{
    if (!dict)
        return std::string();
    const PlistNode *n = dict->get(key);
    return n ? n->asString() : std::string();
}

} // namespace hfs
