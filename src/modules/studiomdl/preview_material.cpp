#include "modules/studiomdl/bind.h"
#include "preview_material.h"
#include "preview_texture.h"

#include "game_filesystem.h"
#include "vmt_patch.h"

#include <algorithm>
#include <span>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pysmdl {

const char *typed_method_doc(const std::string &qualname, const char *doc, bool is_method); // core.cpp

namespace {
namespace fs = std::filesystem;

constexpr const char *kPlaceholder = "__pylib_texture_";
constexpr std::int64_t kVmtLimit = 1024 * 1024;

// Owned reference to a Texture; copies share it.
class Held {
public:
    Held() = default;
    explicit Held(PyObject *object) : m_object(Py_NewRef(object)) {}
    Held(const Held &other) : m_object(Py_XNewRef(other.m_object)) {}
    Held(Held &&other) noexcept : m_object(std::exchange(other.m_object, nullptr)) {}
    Held &operator=(Held other) noexcept {
        std::swap(m_object, other.m_object);
        return *this;
    }
    ~Held() { Py_XDECREF(m_object); }
    PyObject *get() const { return m_object; }

private:
    PyObject *m_object = nullptr;
};

// Parameter table value; also the parsed form of VMT text (textures only ever come from Python).
struct Node {
    enum Kind { Text, Texture, Block } kind = Text;
    std::string key, text;
    Held texture;
    std::shared_ptr<hlmv::TextureAsset> asset;
    std::uint64_t id = 0; // placeholder identity of a Texture value
    std::vector<Node> children;
    size_t begin = 0, end = 0, close = 0; // source span of a parsed node; close: a block's '}'
};
using Entries = std::vector<Node>;

struct State {
    std::string shader = "VertexLitGeneric", name;
    std::optional<std::string> path;
    std::optional<std::string> original; // source text, patched in place by to_vmt
    Entries entries;
    std::uint64_t revision = 1;
    bool published = false;
    std::shared_ptr<hlmv::MaterialAsset> asset = std::make_shared<hlmv::MaterialAsset>();
};

struct MaterialObject {
    PyObject_HEAD
    State *state;
};

PyTypeObject *MaterialType = nullptr;

State &state_of(PyObject *object) { return *reinterpret_cast<MaterialObject *>(object)->state; }

// ---------------------------------------------------------------------------------------------------------------------
// Text helpers

char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? char(c | 0x20) : c; }

std::string lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), lower_ascii);
    return out;
}

bool ieq(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return lower_ascii(x) == lower_ascii(y); });
}

bool is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

bool bad_token_char(char c) { return is_space(c) || c == '"' || c == '{' || c == '}' || c == '\0'; }

bool bad_token(std::string_view text) { return text.empty() || std::ranges::any_of(text, bad_token_char); }

bool bad_value(std::string_view text) { return text.find_first_of(std::string_view("\"\r\n\0", 4)) != std::string_view::npos; }

PyObject *str_obj(std::string_view text) {
    return PyUnicode_DecodeUTF8(text.data(), Py_ssize_t(text.size()), "replace");
}

std::string attr_string(PyObject *object, const char *name) {
    Ref value = Ref::check(PyObject_GetAttrString(object, name));
    return Conv<std::string>::from(value.get(), name);
}

std::string number(double value) {
    if (!std::isfinite(value))
        raise(PyExc_ValueError, "VMT numbers must be finite");
    char buffer[40];
    return {buffer, std::to_chars(buffer, buffer + sizeof buffer, value).ptr};
}

// ---------------------------------------------------------------------------------------------------------------------
// VMT text <-> Entries (KeyValues tokens as PatchVmtText reads them)

struct Token {
    enum Kind { Text, Open, Close } kind;
    std::string text;
    size_t begin, end; // source span, quotes included
};

std::vector<Token> tokenize(std::string_view s) {
    std::vector<Token> tokens;
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (is_space(c)) {
            ++i;
        } else if (s.substr(i, 3) == "\xEF\xBB\xBF") {
            i += 3;
        } else if (s.substr(i, 2) == "//") {
            while (i < s.size() && s[i] != '\n')
                ++i;
        } else if (c == '{' || c == '}') {
            tokens.push_back({c == '{' ? Token::Open : Token::Close, {}, i, i + 1});
            ++i;
        } else if (c == '"') {
            const auto end = s.find('"', i + 1);
            if (end == std::string_view::npos)
                throw std::runtime_error("unterminated quoted string in VMT");
            tokens.push_back({Token::Text, std::string(s.substr(i + 1, end - i - 1)), i, end + 1});
            i = end + 1;
        } else {
            size_t end = i;
            while (end < s.size() && !bad_token_char(s[end]))
                ++end;
            tokens.push_back({Token::Text, std::string(s.substr(i, end - i)), i, end});
            i = end;
        }
    }
    return tokens;
}

// close: offset of this block's '}'
void parse_block(const std::vector<Token> &tokens, size_t &i, Entries &out, size_t &close, int depth) {
    if (depth > 64)
        throw std::runtime_error("VMT blocks are nested too deeply");
    while (i < tokens.size()) {
        const auto &name = tokens[i++];
        if (name.kind == Token::Close) {
            close = name.begin;
            return;
        }
        if (name.kind != Token::Text || i == tokens.size())
            break;
        const auto &next = tokens[i++];
        Node &node = out.emplace_back();
        node.key = name.text;
        node.begin = name.begin;
        if (next.kind == Token::Open) {
            node.kind = Node::Block;
            parse_block(tokens, i, node.children, node.close, depth + 1);
            node.end = node.close + 1;
        } else if (next.kind == Token::Text) {
            node.text = next.text;
            node.end = next.end;
        } else {
            break;
        }
    }
    throw std::runtime_error("unbalanced braces in VMT");
}

struct Parsed {
    std::string shader;
    size_t shader_begin = 0, shader_end = 0, close = 0; // the shader token and the root '}'
    Entries entries;
};

Parsed parse_vmt(std::string_view text) {
    const auto tokens = tokenize(text);
    if (tokens.size() < 2 || tokens[0].kind != Token::Text || tokens[1].kind != Token::Open)
        throw std::runtime_error("VMT does not start with a shader block");
    Parsed parsed;
    parsed.shader = tokens[0].text;
    parsed.shader_begin = tokens[0].begin;
    parsed.shader_end = tokens[0].end;
    size_t next = 2;
    parse_block(tokens, next, parsed.entries, parsed.close, 0);
    return parsed;
}

// Nodes as VMT lines at `indent`, each ended by `eol`.
void render(std::string &out, std::span<const Node> nodes, const std::string &indent, const std::string &eol) {
    for (const Node &node : nodes) {
        out += indent + '"' + node.key + '"';
        if (node.kind == Node::Block) {
            out += eol + indent + '{' + eol;
            render(out, node.children, indent + '\t', eol);
            out += indent + '}' + eol;
        } else {
            out += " \"" + node.text + '"' + eol;
        }
    }
}

std::string canonical(const std::string &shader, const Entries &entries) {
    std::string out = '"' + shader + "\"\n{\n";
    render(out, entries, "\t", "\n");
    return out + "}\n";
}

bool same(const Entries &a, const Entries &b);

bool same_node(const Node &x, const Node &y) {
    return x.kind == y.kind && ieq(x.key, y.key) && x.text == y.text && same(x.children, y.children);
}

bool same(const Entries &a, const Entries &b) { return std::ranges::equal(a, b, same_node); }

// ---------------------------------------------------------------------------------------------------------------------
// Where a parameter lives, as PatchVmtText reads and writes it: the active fallback block over the root, or for a
// "patch" VMT the replace and insert blocks (new parameters go to insert).

Node *block_named(Entries &entries, std::string_view name) {
    for (Node &node : entries)
        if (node.kind == Node::Block && ieq(node.key, name))
            return &node;
    return nullptr;
}

// Highest precedence first.
std::vector<Entries *> precedence(Entries &root, std::string_view shader) {
    std::vector<Entries *> order;
    if (ieq(shader, "patch")) {
        for (const char *name : {"replace", "insert"})
            if (Node *block = block_named(root, name))
                order.push_back(&block->children);
    } else {
        for (const std::string_view condition : kVmtFallbackConditions) {
            Node *block = block_named(root, condition);
            if (!block)
                block = block_named(root, std::string(shader) + '_' + std::string(condition));
            if (block) {
                order.push_back(&block->children);
                break;
            }
        }
    }
    order.push_back(&root);
    return order;
}

Entries &home(Entries &root, std::string_view shader) {
    if (!ieq(shader, "patch"))
        return root;
    if (Node *insert = block_named(root, "insert"))
        return insert->children;
    Node &insert = root.emplace_back();
    insert.kind = Node::Block;
    insert.key = "insert";
    return insert.children;
}

Node *find(Entries &root, std::string_view shader, std::string_view key) {
    for (Entries *list : precedence(root, shader))
        for (Node &node : *list)
            if (ieq(node.key, key))
                return &node;
    return nullptr;
}

// Parameters PatchVmtText sees: lower-case key -> (spelling, value), higher precedence winning.
using Effective = std::map<std::string, std::pair<std::string, std::string>>;

Effective effective(Entries &root, std::string_view shader) {
    Effective result;
    auto order = precedence(root, shader);
    if (ieq(shader, "patch"))
        order.pop_back(); // the patch's own include lines are not parameters
    for (auto it = order.rbegin(); it != order.rend(); ++it)
        for (const Node &node : **it)
            if (node.kind != Node::Block)
                result[lower(node.key)] = {node.key, node.text};
    return result;
}

// ---------------------------------------------------------------------------------------------------------------------
// Serialization

using TokenFn = std::function<std::string(const Node &)>;

Entries resolve(const Entries &entries, const TokenFn &token) {
    Entries out;
    for (const Node &node : entries) {
        Node &copy = out.emplace_back();
        copy.kind = node.kind == Node::Block ? Node::Block : Node::Text;
        copy.key = node.key;
        copy.text = node.kind == Node::Texture ? token(node) : node.text;
        copy.children = resolve(node.children, token);
    }
    return out;
}

struct Edit {
    size_t begin, end;
    std::string text;
};

constexpr size_t npos = std::string_view::npos;

size_t line_start(std::string_view text, size_t at) { return at == 0 ? 0 : text.rfind('\n', at - 1) + 1; } // npos + 1 == 0

bool only_space(std::string_view text, size_t begin, size_t end) {
    return std::all_of(text.begin() + std::ptrdiff_t(begin), text.begin() + std::ptrdiff_t(end), is_space);
}

// Start of the line of a node when nothing precedes it there, else npos.
size_t line_of(std::string_view text, const Node &node) {
    const auto start = line_start(text, node.begin);
    return only_space(text, start, node.begin) ? start : npos;
}

// End (past its line break) of the line holding `from` when only a // comment follows `from` on it, else npos.
size_t rest_of_line(std::string_view text, size_t from) {
    const auto newline = text.find('\n', from);
    const auto end = newline == npos ? text.size() : newline + 1;
    const auto rest = text.substr(from, end - from);
    const auto first = rest.find_first_not_of(" \t\n\v\f\r");
    return first == npos || rest.substr(first, 2) == "//" ? end : npos;
}

// Text edits turning the parsed `have` (the entries of the container closed at `close`) into `want`: only the nodes
// between the unchanged head and tail are rewritten, recursing into a block that changed in place.
void diff(std::string_view text, const std::string &eol, const Entries &have, const Entries &want, size_t close,
          const std::string &child_indent, std::vector<Edit> &edits) {
    size_t head = 0, tail = 0;
    while (head < have.size() && head < want.size() && same_node(have[head], want[head]))
        ++head;
    while (tail < have.size() - head && tail < want.size() - head &&
           same_node(have[have.size() - 1 - tail], want[want.size() - 1 - tail]))
        ++tail;
    const size_t old_count = have.size() - head - tail, new_count = want.size() - head - tail;
    if (!old_count && !new_count)
        return;
    if (old_count == 1 && new_count == 1 && have[head].kind == Node::Block && want[head].kind == Node::Block &&
        ieq(have[head].key, want[head].key)) {
        const Node &block = have[head];
        const auto start = line_of(text, block);
        const auto indent = start == npos ? std::string() : std::string(text.substr(start, block.begin - start));
        diff(text, eol, block.children, want[head].children, block.close, indent + '\t', edits);
        return;
    }
    // New lines take the indent of the neighbouring sibling that starts its line.
    std::string indent = child_indent;
    if (!have.empty()) {
        const Node &sibling = have[std::min(head, have.size() - 1)];
        if (const auto start = line_of(text, sibling); start != npos)
            indent = text.substr(start, sibling.begin - start);
    }
    std::string lines;
    render(lines, std::span<const Node>(want).subspan(head, new_count), indent, eol);
    std::string inline_text = lines.substr(std::min(indent.size(), lines.size())); // for nodes sharing a line with other tokens
    if (inline_text.ends_with(eol))
        inline_text.resize(inline_text.size() - eol.size());
    if (old_count) {
        const Node &first = have[head], &last = have[head + old_count - 1];
        const auto start = line_of(text, first), end = rest_of_line(text, last.end);
        if (start != npos && end != npos)
            edits.push_back({start, end, lines});
        else
            edits.push_back({first.begin, last.end, inline_text});
    } else if (head < have.size()) {
        const auto start = line_of(text, have[head]);
        if (start != npos)
            edits.push_back({start, start, lines});
        else
            edits.push_back({have[head].begin, have[head].begin, inline_text + eol});
    } else {
        const auto start = line_start(text, close);
        if (only_space(text, start, close))
            edits.push_back({start, start, lines});
        else
            edits.push_back({close, close, eol + lines});
    }
}

// The original text with the changes applied in place, so comments and layout outside the changed nodes stay.
std::optional<std::string> patched(const State &s, Entries &want) {
    try {
        std::string text = *s.original;
        auto base = parse_vmt(text);
        if (base.shader != s.shader) {
            const bool quoted = text[base.shader_begin] == '"';
            text.replace(base.shader_begin, base.shader_end - base.shader_begin, quoted ? '"' + s.shader + '"' : s.shader);
            base = parse_vmt(text);
        }
        // Parameters first: PatchVmtText keeps the layout and trailing comments of the lines it edits.
        const auto before = effective(base.entries, base.shader), after = effective(want, s.shader);
        MaterialEdits parameters;
        for (const auto &[key, entry] : before)
            if (!after.contains(key))
                parameters[entry.first] = std::nullopt;
        for (const auto &[key, entry] : after)
            if (const auto it = before.find(key); it == before.end() || it->second.second != entry.second)
                parameters[entry.first] = entry.second;
        if (!parameters.empty())
            try {
                text = PatchVmtText(text, parameters);
            } catch (const std::runtime_error &) { // the span edits below still apply
            }
        const auto have = parse_vmt(text);
        std::vector<Edit> edits;
        diff(text, text.find("\r\n") != npos ? "\r\n" : "\n", have.entries, want, have.close, "\t", edits);
        std::ranges::sort(edits, std::greater<>{}, &Edit::begin);
        for (const auto &edit : edits)
            text.replace(edit.begin, edit.end - edit.begin, edit.text);
        const auto result = parse_vmt(text);
        if (ieq(result.shader, s.shader) && same(result.entries, want))
            return text;
    } catch (const std::runtime_error &) {
    }
    return std::nullopt;
}

std::string emit(const State &s, const TokenFn &token) {
    Entries want = resolve(s.entries, token);
    if (s.original)
        if (auto text = patched(s, want))
            return *text;
    return canonical(s.shader, want);
}

void walk(const Entries &entries, const std::function<void(const Node &)> &visit) {
    for (const Node &node : entries) {
        visit(node);
        walk(node.children, visit);
    }
}

// Texture objects in the renderer's VMT: the public name when it is unique and no plain string could mean another
// texture, else a placeholder.
struct NativeTokens {
    std::unordered_map<const Node *, std::string> token;
    std::map<std::string, std::shared_ptr<hlmv::TextureAsset>, std::less<>> textures;

    explicit NativeTokens(const Entries &entries) {
        std::set<std::string> strings, clashes;
        std::map<std::string, const hlmv::TextureAsset *> owners;
        std::vector<std::pair<const Node *, std::string>> named;
        walk(entries, [&](const Node &node) {
            if (node.kind == Node::Text)
                strings.insert(lower(node.text));
            if (node.kind != Node::Texture)
                return;
            auto name = preview_texture_name(node.texture.get());
            if (!name.empty() && !bad_token(name) && !bad_value(name)) {
                const auto [it, fresh] = owners.try_emplace(lower(name), node.asset.get());
                if (!fresh && it->second != node.asset.get())
                    clashes.insert(it->first);
            } else {
                name.clear();
            }
            named.emplace_back(&node, std::move(name));
        });
        for (auto &[node, name] : named) {
            const auto key = lower(name);
            auto text = name.empty() || clashes.contains(key) || strings.contains(key) ? kPlaceholder + std::to_string(node->id)
                                                                                      : std::move(name);
            textures.try_emplace(text, node->asset);
            token.emplace(node, std::move(text));
        }
    }
};

void publish(State &s) {
    NativeTokens tokens(s.entries);
    auto content = std::make_shared<hlmv::MaterialContent>();
    content->vmt = emit(s, [&](const Node &node) { return tokens.token.at(&node); });
    content->path = s.path.value_or("");
    content->textures = std::move(tokens.textures);
    s.asset->store(std::move(content));
    s.published = true;
}

void touch(State &s) {
    ++s.revision;
    publish(s);
}

std::string public_name(const Node &node) {
    auto name = preview_texture_name(node.texture.get());
    if (name.empty())
        raise(PyExc_ValueError, "texture parameter %s has no name; name the Texture or use save(textures_dir=...)",
              node.key.c_str());
    if (bad_value(name))
        raise(PyExc_ValueError, "texture name of %s cannot be written to a VMT", node.key.c_str());
    return name;
}

// ---------------------------------------------------------------------------------------------------------------------
// Python values -> Nodes

std::uint64_t next_texture_id = 0;

std::string key_of(PyObject *object) {
    auto key = Conv<std::string>::from(object, "key");
    if (bad_token(key))
        raise(PyExc_ValueError, "invalid VMT key '%.100s'", key.c_str());
    return key;
}

std::string text_of(std::string text) {
    if (bad_value(text))
        raise(PyExc_ValueError, "VMT values cannot contain quotes, line breaks or NUL");
    return text;
}

Node make_node(std::string key, PyObject *value);

double real_of(PyObject *value) {
    const double real = PyFloat_AsDouble(value);
    if (real == -1 && PyErr_Occurred())
        throw_py();
    return real;
}

std::string integer_text(PyObject *value) {
    Ref index = Ref::check(PyNumber_Index(value));
    const long long integer = PyLong_AsLongLong(index.get());
    if (integer == -1 && PyErr_Occurred())
        throw_py();
    return std::to_string(integer);
}

void fill_block(Node &node, PyObject *mapping) {
    Ref items = Ref::check(PyMapping_Items(mapping));
    const auto count = PyList_Size(items.get());
    for (Py_ssize_t i = 0; i < count; ++i) {
        PyObject *pair = PyList_GetItem(items.get(), i);
        PyObject *item = PyTuple_GetItem(pair, 1);
        if (item != Py_None)
            node.children.push_back(make_node(key_of(PyTuple_GetItem(pair, 0)), item));
    }
}

Node make_node(std::string key, PyObject *value) {
    Node node;
    node.key = std::move(key);
    if (PyUnicode_Check(value)) {
        node.text = text_of(Conv<std::string>::from(value, "value"));
    } else if (auto asset = preview_texture(value)) {
        node.kind = Node::Texture;
        node.texture = Held(value);
        node.asset = std::move(asset);
        node.id = ++next_texture_id;
    } else if (PyBool_Check(value)) {
        node.text = value == Py_True ? "1" : "0";
    } else if (PyLong_Check(value) || PyFloat_Check(value)) {
        node.text = PyLong_Check(value) ? integer_text(value) : number(real_of(value));
    } else if (PyObject_HasAttrString(value, "keys")) {
        if (Py_EnterRecursiveCall(" while converting a VMT block"))
            throw_py();
        struct Leave {
            ~Leave() { Py_LeaveRecursiveCall(); }
        } leave;
        node.kind = Node::Block;
        fill_block(node, value);
    } else if (PySequence_Check(value)) { // numpy arrays are sequences too
        const auto size = PySequence_Size(value);
        if (size < 0)
            throw_py();
        if (size == 0)
            raise(PyExc_ValueError, "a VMT vector needs at least one number");
        node.text = "[";
        for (Py_ssize_t i = 0; i < size; ++i) {
            Ref item = Ref::check(PySequence_GetItem(value, i));
            node.text += (i ? " " : "") + number(real_of(item.get()));
        }
        node.text += "]";
    } else if (PyIndex_Check(value)) { // numpy integer scalars
        node.text = integer_text(value);
    } else if (PyNumber_Check(value)) {
        node.text = number(real_of(value));
    } else {
        raise(PyExc_TypeError, "unsupported VMT parameter value of type %s", type_name(value));
    }
    return node;
}

using Change = std::pair<std::string, std::optional<Node>>;

Change make_change(PyObject *key, PyObject *value) {
    auto name = key_of(key);
    if (value == Py_None)
        return {std::move(name), std::nullopt};
    return {name, make_node(name, value)};
}

bool remove_key(State &s, std::string_view key) {
    bool removed = false;
    for (Entries *list : precedence(s.entries, s.shader))
        removed |= std::erase_if(*list, [&](const Node &node) { return ieq(node.key, key); }) > 0;
    return removed;
}

void set_value(State &s, Node node) {
    Node *hit = node.kind == Node::Block ? nullptr : find(s.entries, s.shader, node.key);
    if (node.kind == Node::Block)
        for (Node &candidate : s.entries)
            if (ieq(candidate.key, node.key)) {
                hit = &candidate;
                break;
            }
    if (hit) {
        node.key = hit->key;
        *hit = std::move(node);
    } else {
        home(s.entries, s.shader).push_back(std::move(node));
    }
}

bool apply(State &s, std::vector<Change> &changes) {
    bool changed = false;
    for (auto &[key, node] : changes) {
        if (node)
            set_value(s, std::move(*node)), changed = true;
        else
            changed |= remove_key(s, key);
    }
    return changed;
}

PyObject *node_value(const Node &node) {
    if (node.kind == Node::Text)
        return str_obj(node.text);
    if (node.kind == Node::Texture)
        return Py_NewRef(node.texture.get());
    Ref dict = Ref::check(PyDict_New());
    for (const Node &child : node.children) {
        Ref key = Ref::check(str_obj(child.key)), value = Ref::check(node_value(child));
        if (PyDict_SetItem(dict.get(), key.get(), value.get()) < 0)
            throw_py();
    }
    return dict.release();
}

// shortcut: texture parameters are recognized by name; a table of every shader's samplers would be the upgrade.
bool texture_key(std::string_view key, std::string_view text) {
    static constexpr std::string_view suffixes[] = {"texture", "texture2", "map", "map2", "mask", "mask2"};
    static constexpr std::string_view exact[] = {"$detail", "$detail2", "$iris", "$envmap", "$cornea"};
    const auto name = lower(key);
    const bool known = std::ranges::any_of(suffixes, [&](auto s) { return name.ends_with(s); }) ||
                       std::ranges::find(exact, name) != std::end(exact);
    return known && !text.empty() && !std::ranges::all_of(text, [](char c) { return c && std::strchr("0123456789.-+eE[]{} ", c) != nullptr; });
}

// ---------------------------------------------------------------------------------------------------------------------
// Construction

PyObject *wrap(std::unique_ptr<State> state) {
    Ref object = Ref::check(PyType_GenericAlloc(MaterialType, 0));
    reinterpret_cast<MaterialObject *>(object.get())->state = state.release();
    return object.release();
}

bool blank(std::string_view text) {
    return std::ranges::all_of(text, is_space) || text == "\xEF\xBB\xBF";
}

PyObject *from_text(std::string_view text, std::string_view name, std::string_view path) {
    auto state = std::make_unique<State>();
    state->name = name;
    if (!path.empty())
        state->path = std::string(path);
    if (!blank(text)) {
        try {
            if (text.find('\0') != std::string_view::npos)
                throw std::runtime_error("VMT contains a NUL character");
            auto parsed = parse_vmt(text);
            state->shader = std::move(parsed.shader);
            state->entries = std::move(parsed.entries);
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what(), path);
            throw_py();
        }
        state->original = std::string(text);
        publish(*state);
    }
    return wrap(std::move(state));
}

// "<dir>/materials/models/x/body.vmt" -> "models/x/body"
std::string material_name(const std::string &path) {
    const fs::path file(std::u8string(path.begin(), path.end()));
    fs::path relative;
    bool found = false;
    for (const auto &part : file.parent_path()) {
        const auto text = part.u8string();
        if (ieq(std::string(text.begin(), text.end()), "materials")) {
            relative.clear();
            found = true;
        } else if (found) {
            relative /= part;
        }
    }
    const auto text = (relative / file.stem()).generic_u8string();
    return {text.begin(), text.end()};
}

// ---------------------------------------------------------------------------------------------------------------------
// Python type

PyObject *Material_new(PyTypeObject *type, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("Material", args, kwargs, {"shader", "params", "name"}, 0, 2);
        auto state = std::make_unique<State>();
        state->shader = a.get<std::string>(0, "VertexLitGeneric");
        if (bad_token(state->shader))
            raise(PyExc_ValueError, "invalid shader name");
        state->name = a.get<std::string>(2);
        if (a.has(1)) {
            if (!PyObject_HasAttrString(a[1], "keys"))
                raise(PyExc_TypeError, "params must be a mapping, not %s", type_name(a[1]));
            Node block;
            fill_block(block, a[1]);
            state->entries = std::move(block.children);
        }
        publish(*state);
        return wrap(std::move(state));
    });
}

void Material_dealloc(PyObject *object) {
    delete reinterpret_cast<MaterialObject *>(object)->state;
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

PyObject *Material_from_vmt(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_vmt", args, kwargs, {"text", "name", "path"}, 1, 1);
        const auto text = Conv<std::string>::from(a[0], "text");
        const auto path = a.has(2) ? fs_path(a[2], "path", false) : std::string();
        return from_text(text, a.get<std::string>(1), path);
    });
}

PyObject *Material_from_file(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_file", args, kwargs, {"path"}, 1, 1);
        const auto path = fs_path(a[0], "path", false);
        std::string text;
        try {
            text = ReadAssetFile(path, kVmtLimit);
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_IO, e.what(), path);
            throw_py();
        }
        return from_text(text, material_name(path), path);
    });
}

PyObject *Material_getitem(PyObject *self, PyObject *key) {
    return guarded([&]() -> PyObject * {
        auto &s = state_of(self);
        const Node *node = find(s.entries, s.shader, Conv<std::string>::from(key, "key"));
        if (!node) {
            PyErr_SetObject(PyExc_KeyError, key);
            throw_py();
        }
        return node_value(*node);
    });
}

int Material_setitem(PyObject *self, PyObject *key, PyObject *value) {
    return guarded([&]() -> int {
        auto &s = state_of(self);
        if (!value) { // del material[key]
            if (!remove_key(s, Conv<std::string>::from(key, "key"))) {
                PyErr_SetObject(PyExc_KeyError, key);
                throw_py();
            }
            touch(s);
            return 0;
        }
        std::vector<Change> changes;
        changes.push_back(make_change(key, value));
        if (apply(s, changes))
            touch(s);
        return 0;
    });
}

int Material_contains(PyObject *self, PyObject *key) {
    return guarded([&]() -> int {
        auto &s = state_of(self);
        return find(s.entries, s.shader, Conv<std::string>::from(key, "key")) != nullptr;
    });
}

PyObject *Material_items(PyObject *self, PyObject *) {
    return guarded([&]() -> PyObject * {
        const auto &s = state_of(self);
        Ref list = Ref::check(PyList_New(0));
        for (const Node &node : s.entries) {
            Ref key = Ref::check(str_obj(node.key)), value = Ref::check(node_value(node));
            Ref pair = Ref::check(PyTuple_Pack(2, key.get(), value.get()));
            if (PyList_Append(list.get(), pair.get()) < 0)
                throw_py();
        }
        return list.release();
    });
}

PyObject *Material_update(PyObject *self, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto &s = state_of(self);
        Args a("update", args, kwargs, {"params"}, 1, 1);
        if (!PyObject_HasAttrString(a[0], "keys"))
            raise(PyExc_TypeError, "params must be a mapping, not %s", type_name(a[0]));
        Ref items = Ref::check(PyMapping_Items(a[0]));
        std::vector<Change> changes;
        for (Py_ssize_t i = 0, count = PyList_Size(items.get()); i < count; ++i) {
            PyObject *pair = PyList_GetItem(items.get(), i);
            changes.push_back(make_change(PyTuple_GetItem(pair, 0), PyTuple_GetItem(pair, 1)));
        }
        if (apply(s, changes))
            touch(s);
        return none();
    });
}

PyObject *Material_textures(PyObject *self, PyObject *) {
    return guarded([&]() -> PyObject * {
        auto &s = state_of(self);
        Ref dict = Ref::check(PyDict_New());
        const auto add = [&](const std::string &key, PyObject *texture) {
            Ref name = Ref::check(str_obj(key));
            if (PyDict_SetItem(dict.get(), name.get(), texture) < 0)
                throw_py();
        };
        auto order = precedence(s.entries, s.shader);
        if (ieq(s.shader, "patch"))
            order.pop_back();
        std::map<std::string, const Node *> winners; // lower-case key -> value the material system reads
        for (auto it = order.rbegin(); it != order.rend(); ++it)
            for (const Node &node : **it)
                if (node.kind != Node::Block)
                    winners[lower(node.key)] = &node;
        for (const auto &[_, node] : winners) {
            if (node->kind == Node::Texture) {
                add(node->key, node->texture.get());
            } else if (texture_key(node->key, node->text)) {
                Ref texture = Ref::check(preview_game_texture(node->text));
                add(node->key, texture.get());
            }
        }
        return dict.release();
    });
}

PyObject *Material_copy(PyObject *self, PyObject *) {
    return guarded([&]() -> PyObject * {
        auto state = std::make_unique<State>(state_of(self));
        state->asset = std::make_shared<hlmv::MaterialAsset>();
        state->revision = 1;
        state->published = false;
        if (state_of(self).published)
            publish(*state);
        return wrap(std::move(state));
    });
}

PyObject *Material_to_vmt(PyObject *self, PyObject *) {
    return guarded([&]() -> PyObject * {
        return str_obj(emit(state_of(self), public_name));
    });
}

fs::path to_path(const std::string &utf8) { return fs::path(std::u8string(utf8.begin(), utf8.end())); }

std::string to_utf8(const fs::path &path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

std::string last_component(std::string_view name) { return std::string(name.substr(name.find_last_of("/\\") + 1)); }

struct PlannedTexture {
    std::string reference, file;
    PyObject *texture;
};

PyObject *Material_save(PyObject *self, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto &s = state_of(self);
        Args a("save", args, kwargs, {"path", "textures_dir", "game_dir"}, 0, 1);
        const auto path = a.has(0) ? fs_path(a[0], "path", false) : s.path.value_or("");
        if (path.empty())
            raise(PyExc_ValueError, "the material has no path; pass one to save()");
        const auto textures_dir = a.has(1) ? fs_path(a[1], "textures_dir", false) : std::string();
        const auto game_dir = a.has(2) ? fs_path(a[2], "game_dir", false) : std::string();

        // In-memory textures become VTFs beside each other; the VMT names them relative to <game_dir>/materials.
        std::vector<PlannedTexture> planned;
        std::unordered_map<const Node *, std::string> references;
        if (!textures_dir.empty()) {
            const auto directory = fs::absolute(to_path(textures_dir)).lexically_normal();
            fs::path root;
            if (!game_dir.empty()) {
                root = fs::absolute(to_path(game_dir) / "materials").lexically_normal();
            } else {
                fs::path walked;
                for (const auto &part : directory) {
                    walked /= part;
                    if (ieq(to_utf8(part), "materials"))
                        root = walked;
                }
            }
            walk(s.entries, [&](const Node &node) {
                if (node.kind != Node::Texture)
                    return;
                const auto kind = attr_string(node.texture.get(), "kind");
                if (kind != "vtf" && kind != "pixels")
                    return;
                const auto known = std::ranges::find(planned, node.texture.get(), &PlannedTexture::texture);
                if (known != planned.end()) {
                    references[&node] = known->reference;
                    return;
                }
                auto stem = last_component(preview_texture_name(node.texture.get()));
                if (stem.empty()) {
                    if (last_component(s.name).empty())
                        raise(PyExc_ValueError, "texture parameter %s has no name and the material has none to derive one from",
                              node.key.c_str());
                    stem = last_component(s.name) + '_' + (node.key.starts_with('$') ? node.key.substr(1) : node.key);
                }
                if (bad_token(stem) || bad_value(stem))
                    raise(PyExc_ValueError, "texture file name %s is not valid in a VMT", stem.c_str());
                const auto relative = root.empty() ? fs::path() : (directory / to_path(stem)).lexically_relative(root);
                if (relative.empty() || *relative.begin() == "..")
                    raise(PyExc_ValueError, "textures_dir must be inside the game's materials folder");
                const auto file = to_utf8(directory / to_path(stem + ".vtf"));
                if (std::ranges::any_of(planned, [&](const PlannedTexture &p) { return p.file == file; }))
                    raise(PyExc_ValueError, "two textures would be written to %s", file.c_str());
                const auto reference = relative.generic_u8string();
                planned.push_back({std::string(reference.begin(), reference.end()), file, node.texture.get()});
                references[&node] = planned.back().reference;
            });
        }
        const auto vmt = emit(s, [&](const Node &node) {
            const auto it = references.find(&node);
            return it != references.end() ? it->second : public_name(node);
        });

        std::error_code ignored; // a failure shows up as the write error
        if (!textures_dir.empty())
            fs::create_directories(to_path(textures_dir), ignored);
        fs::create_directories(to_path(path).parent_path(), ignored);
        for (const auto &texture : planned)
            Ref::check(preview_texture_save(texture.texture, texture.file));
        try {
            WriteAssetFile(path, vmt);
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_IO, e.what(), path);
            throw_py();
        }
        return none();
    });
}

PyObject *Material_get_shader(PyObject *self, void *) {
    return guarded([&]() -> PyObject * { return str_obj(state_of(self).shader); });
}

int Material_set_shader(PyObject *self, PyObject *value, void *) {
    return guarded([&]() -> int {
        if (!value)
            raise(PyExc_TypeError, "cannot delete shader");
        auto &s = state_of(self);
        auto shader = Conv<std::string>::from(value, "shader");
        if (bad_token(shader))
            raise(PyExc_ValueError, "invalid shader name");
        s.shader = std::move(shader);
        touch(s);
        return 0;
    });
}

PyObject *Material_get_name(PyObject *self, void *) {
    return guarded([&]() -> PyObject * { return str_obj(state_of(self).name); });
}

int Material_set_name(PyObject *self, PyObject *value, void *) {
    return guarded([&]() -> int {
        if (!value)
            raise(PyExc_TypeError, "cannot delete name");
        auto &s = state_of(self);
        s.name = Conv<std::string>::from(value, "name");
        touch(s);
        return 0;
    });
}

PyObject *Material_get_path(PyObject *self, void *) {
    return guarded([&]() -> PyObject * {
        const auto &path = state_of(self).path;
        return path ? str_obj(*path) : none();
    });
}

PyObject *Material_get_revision(PyObject *self, void *) {
    return guarded([&]() -> PyObject * { return PyLong_FromUnsignedLongLong(state_of(self).revision); });
}

#define PARAM "str | int | float | _abc.Sequence[float] | Texture | Mapping[str, object]"

PyGetSetDef material_attributes[] = {
    {"shader", Material_get_shader, Material_set_shader, const_cast<char *>("str\n--\n\nShader name (the VMT's root block)."), nullptr},
    {"name", Material_get_name, Material_set_name,
     const_cast<char *>("str\n--\n\nMaterial name: what an MDL or load_mesh refers to."), nullptr},
    {"path", Material_get_path, nullptr,
     const_cast<char *>("str | None\n--\n\nOrigin file, the default target of save()."), nullptr},
    {"revision", Material_get_revision, nullptr, const_cast<char *>("int\n--\n\nBumps on every change."), nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

// Static methods first: they are typed by hand, the rest by typed_members.
constexpr int static_methods = 2;
PyMethodDef material_methods[] = {
    {"from_vmt", PYSMDL_METHOD(Material_from_vmt), PYSMDL_KW | METH_STATIC,
     "from_vmt(text: str, *, name: str = '', path: StrPath | None = None) -> Material\n--\n\n"
     "Parse VMT text. `patch` includes are kept as written and resolved by the viewer that binds the material."},
    {"from_file", PYSMDL_METHOD(Material_from_file), PYSMDL_KW | METH_STATIC,
     "from_file(path: StrPath) -> Material\n--\n\nfrom_vmt(read(path), path=path), named by its path under materials/."},
    {"items", PYSMDL_METHOD(Material_items), METH_NOARGS,
     "items() -> list[tuple[str, " PARAM "]]\n--\n\nThe VMT's own entries in order; nested blocks are dicts."},
    {"update", PYSMDL_METHOD(Material_update), PYSMDL_KW,
     "update(params: Mapping[str, " PARAM " | None]) -> None\n--\n\n"
     "Set several parameters (None deletes) with one revision bump."},
    {"textures", PYSMDL_METHOD(Material_textures), METH_NOARGS,
     "textures() -> dict[str, Texture]\n--\n\n"
     "Texture-valued parameters as Texture objects; texture names given as strings become Texture.from_game."},
    {"copy", PYSMDL_METHOD(Material_copy), METH_NOARGS, "copy() -> Material\n--\n\nIndependent table sharing the same Texture objects."},
    {"to_vmt", PYSMDL_METHOD(Material_to_vmt), METH_NOARGS,
     "to_vmt() -> str\n--\n\n"
     "VMT text: a file-backed material's original text patched in place, else canonical formatting. Textures are written"
     " by name; an unnamed in-memory texture raises ValueError."},
    {"save", PYSMDL_METHOD(Material_save), PYSMDL_KW,
     "save(path: StrPath | None = None, *, textures_dir: StrPath | None = None, game_dir: StrPath | None = None)"
     " -> None\n--\n\n"
     "Atomically write to_vmt() to path (default: the material's path). textures_dir: in-memory textures are also"
     " written there as VTFs (named <material name>_<param> unless named) and referenced relative to"
     " <game_dir>/materials (game_dir defaults to the materials folder textures_dir is in)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot material_slots[] = {
    {Py_tp_new, reinterpret_cast<void *>(Material_new)},
    {Py_tp_dealloc, reinterpret_cast<void *>(Material_dealloc)},
    {Py_tp_getset, material_attributes},
    {Py_tp_methods, material_methods},
    {Py_mp_subscript, reinterpret_cast<void *>(Material_getitem)},
    {Py_mp_ass_subscript, reinterpret_cast<void *>(Material_setitem)},
    {Py_sq_contains, reinterpret_cast<void *>(Material_contains)},
    {Py_tp_doc, const_cast<char *>("Material(shader: str = 'VertexLitGeneric', params: Mapping | None = None, *, name: str = '')\n--\n\n"
                                   "A VMT as an editable parameter table (case-insensitive keys, nested blocks as dicts). Edits"
                                   " re-render in every viewer the material is bound to.")},
    {0, nullptr},
};
PyType_Spec material_spec = {"pylib.studiomdl.Material", sizeof(MaterialObject), 0, Py_TPFLAGS_DEFAULT, material_slots};

} // namespace

int init_preview_material(PyObject *module) {
    return guarded([&] {
        add_typing("Material.__new__",
                   "(shader: str = 'VertexLitGeneric', params: Mapping[str, " PARAM "] | None = None, *, name: str = '')"
                   " -> Material");
        add_typing("Material.__getitem__", "(key: str) -> " PARAM);
        add_typing("Material.__setitem__", "(key: str, value: " PARAM " | None) -> None");
        add_typing("Material.__delitem__", "(key: str) -> None");
        add_typing("Material.__contains__", "(key: object) -> bool");
        for (PyMethodDef *def = material_methods; def->ml_name && (def->ml_flags & METH_STATIC); ++def)
            def->ml_doc = typed_method_doc(std::string("Material.") + def->ml_name, def->ml_doc, false);
        if (typed_members("Material", material_methods + static_methods, material_attributes) < 0)
            return -1;
        Ref type = Ref::check(PyType_FromSpec(&material_spec));
        MaterialType = reinterpret_cast<PyTypeObject *>(Py_NewRef(type.get())); // alive for the module's lifetime
        return PyModule_AddObjectRef(module, "Material", type.get());
    });
}

std::shared_ptr<hlmv::MaterialAsset> preview_material(PyObject *object) {
    return MaterialType && object && PyObject_TypeCheck(object, MaterialType) ? state_of(object).asset : nullptr;
}

#ifdef PYLIB_WITH_PREVIEW_SHADER
std::string preview_shader_parameters(PyObject *object, std::map<std::string, std::string, std::less<>> &params,
                                      PyObject *texture_objects) {
    if (!MaterialType || !PyObject_TypeCheck(object, MaterialType))
        raise(PyExc_TypeError, "material must be a Material");
    auto &state = state_of(object);
    if (ieq(state.shader, "patch"))
        raise(PyExc_ValueError, "resolve Patch VMT includes before loading a material shader");

    std::map<std::string, const Node *, std::less<>> embedded;
    std::set<std::string, std::less<>> references;
    for (const auto *entries : precedence(state.entries, state.shader))
        for (const Node &node : *entries) {
            if (node.kind == Node::Block)
                continue;
            const auto [it, added] = params.try_emplace(lower(node.key), node.text);
            if (!added)
                continue;
            if (node.kind == Node::Texture) {
                embedded.emplace(it->first, &node);
            } else {
                std::string_view value = node.text;
                while (!value.empty() && is_space(value.front()))
                    value.remove_prefix(1);
                while (!value.empty() && is_space(value.back()))
                    value.remove_suffix(1);
                if (value.size() >= 4 && ieq(value.substr(value.size() - 4), ".vtf"))
                    value.remove_suffix(4);
                if (value.starts_with(kPlaceholder))
                    references.emplace(value);
            }
        }
    for (const auto &[key, node] : embedded) {
        std::string token = kPlaceholder + std::to_string(node->id);
        while (references.contains(token))
            token += '_';
        if (PyDict_SetItemString(texture_objects, token.c_str(), node->texture.get()) < 0)
            throw_py();
        params.at(key) = std::move(token);
    }
    return state.shader;
}
#endif

PyObject *preview_material_from_vmt(std::string_view text, std::string_view name, std::string_view path) {
    return from_text(text, name, path);
}

} // namespace pysmdl
