#include "modules/studiomdl/bind.h"
#include "preview_texture.h"

#include "game_filesystem.h"

#include "Error.h"
#include "VTFFile.h"
#include "VTFWrapper.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

namespace pysmdl {

const char *typed_method_doc(const std::string &qualname, const char *doc, bool is_method);

namespace {

using hlmv::TextureContent;

constexpr std::int64_t kMaxVtfBytes = std::int64_t(1) << 30;
constexpr size_t kMaxPixelBytes = size_t(1) << 30; // RGBA8 bytes of all faces

// Flags VTFLib derives from the content; everything else of a loaded VTF is carried over when it is re-encoded.
constexpr uint32_t kDerivedFlags = TEXTUREFLAGS_ONEBITALPHA | TEXTUREFLAGS_EIGHTBITALPHA | TEXTUREFLAGS_ENVMAP |
                                   TEXTUREFLAGS_NOMIP;
constexpr uint32_t kOptionFlags = TEXTUREFLAGS_SRGB | TEXTUREFLAGS_NORMAL | TEXTUREFLAGS_CLAMPS | TEXTUREFLAGS_CLAMPT;

// The encoding options of a texture (kept for update()).
struct Options {
    bool srgb = true, normal = false, clamp_s = false, clamp_t = false, mipmaps = true;
    uint32_t extra_flags = 0; // flags of a loaded VTF that have no option of their own
    float bump_scale = 1.0f;

    uint32_t flags() const {
        return extra_flags | (srgb ? TEXTUREFLAGS_SRGB : 0) | (normal ? TEXTUREFLAGS_NORMAL : 0) |
               (clamp_s ? TEXTUREFLAGS_CLAMPS : 0) | (clamp_t ? TEXTUREFLAGS_CLAMPT : 0);
    }
};

// RGBA8 images, top row first: frames, faces or slices (at most one of them is more than 1) of width x height.
struct Pixels {
    std::vector<uint8_t> rgba;
    int frames = 1, faces = 1, slices = 1, width = 0, height = 0;
    size_t images() const { return size_t(frames) * faces * slices; }
};

// A Py_buffer released on scope exit; `ok` is false (exception set) when the object exports none.
struct Buffer {
    Buffer(PyObject *object, int flags) : ok(PyObject_GetBuffer(object, &view, flags) == 0) {}
    ~Buffer() {
        if (ok)
            PyBuffer_Release(&view);
    }
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    Py_buffer view{};
    bool ok;
};

struct Decoded {
    Pixels pixels;
    Options options;
    VTFImageFormat format;
};

struct TextureState {
    std::shared_ptr<hlmv::TextureAsset> asset;
    std::string name;
    Options options;
};

struct TextureObject {
    PyObject_HEAD
    TextureState *state;
};

PyTypeObject *TextureType = nullptr;

TextureState &state_of(PyObject *object) { return *reinterpret_cast<TextureObject *>(object)->state; }

std::string vtf_message(const VTFLib::Diagnostics::CError &error) {
    const char *message = error.Get();
    return message && *message ? message : "VTFLib error";
}

// ---------------------------------------------------------------------------------------------------------------------
// VTF encoding / decoding

std::string serialize(const VTFLib::CVTFFile &file) {
    VTFLib::Diagnostics::CError error;
    const uint32_t guess = file.GetSize(error);
    std::string out(guess ? guess : 16 * 1024, '\0');
    uint32_t written = 0;
    if (!file.Save(out.data(), uint32_t(out.size()), written, error)) {
        if (written <= out.size())
            throw std::runtime_error(vtf_message(error));
        out.assign(written, '\0'); // the buffer was too small: VTFLib reported the real size
        VTFLib::Diagnostics::CError retry;
        if (!file.Save(out.data(), uint32_t(out.size()), written, retry))
            throw std::runtime_error(vtf_message(retry));
    }
    out.resize(written);
    return out;
}

struct Encoded {
    std::string bytes;
    int width, height;
};

// The sizes are kept as they are: VTFLib stores any size (only the game wants powers of two).
Encoded encode(const Pixels &pixels, const Options &options, VTFImageFormat format, bool mipmaps) {
    if (pixels.frames > 1 && pixels.faces > 1)
        raise(PyExc_ValueError, "a texture with both frames and faces can't be encoded");
    if (pixels.slices > 1 && mipmaps)
        raise(PyExc_ValueError, "mipmaps can't be generated for a volume texture (pass mipmaps=False)");
    SVTFCreateOptions create;
    vlImageCreateDefaultCreateStructure(&create);
    create.imageFormat = format;
    create.mipmaps = mipmaps;
    create.flags = options.flags();
    create.bumpScale = options.bump_scale;
    create.sRGB = options.srgb;
    create.resize = false;
    // Cube maps without a sphere map face need 7.5; older versions expect the seventh face.
    if (pixels.faces == 6)
        create.version[1] = VTF_MINOR_VERSION_MIN_NO_SPHERE_MAP;
    const size_t image_bytes = size_t(pixels.width) * pixels.height * 4;
    std::vector<uint8_t *> images(pixels.images());
    for (size_t i = 0; i < images.size(); ++i)
        images[i] = const_cast<uint8_t *>(pixels.rgba.data()) + image_bytes * i;
    VTFLib::CVTFFile file;
    VTFLib::Diagnostics::CError error;
    if (!file.Create(uint32_t(pixels.width), uint32_t(pixels.height), uint32_t(pixels.frames),
                     uint32_t(pixels.faces), uint32_t(pixels.slices), images.data(), create, error))
        throw std::runtime_error(vtf_message(error));
    return {serialize(file), int(file.GetWidth()), int(file.GetHeight())};
}

Options options_of(const VTFLib::CVTFFile &file) {
    const uint32_t flags = file.GetFlags();
    Options options;
    options.srgb = flags & TEXTUREFLAGS_SRGB;
    options.normal = flags & TEXTUREFLAGS_NORMAL;
    options.clamp_s = flags & TEXTUREFLAGS_CLAMPS;
    options.clamp_t = flags & TEXTUREFLAGS_CLAMPT;
    options.mipmaps = !(flags & TEXTUREFLAGS_NOMIP);
    options.extra_flags = flags & ~(kDerivedFlags | kOptionFlags);
    options.bump_scale = file.GetBumpmapScale();
    return options;
}

// Parses VTF data; ValueError when it is not a valid VTF.
void load(VTFLib::CVTFFile &file, std::string_view data) {
    VTFLib::Diagnostics::CError error;
    if (data.size() > UINT32_MAX)
        raise(PyExc_ValueError, "invalid VTF data: larger than 4 GiB");
    if (!file.Load(data.data(), uint32_t(data.size()), error))
        raise(PyExc_ValueError, "invalid VTF data: %s", vtf_message(error).c_str());
}

// Mip 0 of every frame, face (the legacy sphere map face is dropped) or slice as RGBA8.
Decoded decode(std::string_view data) {
    VTFLib::CVTFFile file;
    load(file, data);
    Decoded decoded;
    decoded.options = options_of(file);
    decoded.format = file.GetFormat();
    Pixels &pixels = decoded.pixels;
    pixels.width = int(file.GetWidth());
    pixels.height = int(file.GetHeight());
    pixels.frames = int(file.GetFrameCount());
    pixels.faces = file.GetFaceCount() >= 6 ? 6 : 1;
    pixels.slices = int(file.GetDepth());
    if ((pixels.frames > 1) + (pixels.faces > 1) + (pixels.slices > 1) > 1)
        raise(PyExc_ValueError, "a texture combining frames, faces or slices can't be encoded again");
    const size_t image_bytes = size_t(pixels.width) * pixels.height * 4;
    if (image_bytes * pixels.images() > kMaxPixelBytes)
        raise(PyExc_ValueError, "the texture is too large to be encoded again");
    pixels.rgba.resize(image_bytes * pixels.images());
    size_t index = 0; // at most one of the three loops runs more than once
    for (int frame = 0; frame < pixels.frames; ++frame)
        for (int face = 0; face < pixels.faces; ++face)
            for (int slice = 0; slice < pixels.slices; ++slice, ++index) {
                uint8_t *source = file.GetData(frame, face, slice, 0), *target = pixels.rgba.data() + image_bytes * index;
                VTFLib::Diagnostics::CError error;
                if (!source)
                    raise(PyExc_ValueError, "invalid VTF data: missing image data");
                if (decoded.format == IMAGE_FORMAT_RGBA8888)
                    std::memcpy(target, source, image_bytes);
                else if (!VTFLib::CVTFFile::Convert(source, target, file.GetWidth(), file.GetHeight(), decoded.format,
                                                    IMAGE_FORMAT_RGBA8888, error))
                    throw std::runtime_error(vtf_message(error));
            }
    return decoded;
}

// ---------------------------------------------------------------------------------------------------------------------
// Pixel input

Pixels read_pixels(PyObject *object) {
    constexpr const char *usage = "pixels must be a uint8 or float32 array of shape (H, W, 4) or (6, H, W, 4)";
    Buffer buffer(object, PyBUF_RECORDS_RO);
    if (!buffer.ok) {
        PyErr_Clear();
        raise(PyExc_TypeError, "%s", usage);
    }
    Py_buffer &view = buffer.view;
    const char *format = view.format ? view.format : "B";
    while (*format == '@' || *format == '=' || *format == '<')
        ++format;
    const bool bytes = view.itemsize == 1 && !std::strcmp(format, "B");
    if (!bytes && !(view.itemsize == 4 && !std::strcmp(format, "f")))
        raise(PyExc_TypeError, "%s", usage);
    if (view.ndim != 3 && view.ndim != 4)
        raise(PyExc_ValueError, "%s, got %d dimension(s)", usage, view.ndim);
    Pixels pixels;
    const int d = view.ndim - 3;
    pixels.faces = d ? int(view.shape[0]) : 1;
    if (d && pixels.faces != 6)
        raise(PyExc_ValueError, "a cube map needs 6 faces, got %d", pixels.faces);
    const Py_ssize_t height = view.shape[d], width = view.shape[d + 1];
    if (view.shape[d + 2] != 4)
        raise(PyExc_ValueError, "pixels need 4 channels (RGBA), got %zd", view.shape[d + 2]);
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535 ||
        size_t(width) * size_t(height) * 4 * pixels.faces > kMaxPixelBytes)
        raise(PyExc_ValueError, "unsupported image size %zdx%zd", width, height);
    if (d && width != height)
        raise(PyExc_ValueError, "cube map faces must be square, got %zdx%zd", width, height);
    pixels.width = int(width);
    pixels.height = int(height);

    const void *source = view.buf;
    std::vector<char> copy;
    if (!PyBuffer_IsContiguous(&view, 'C')) {
        copy.resize(size_t(view.len));
        if (PyBuffer_ToContiguous(copy.data(), &view, view.len, 'C') < 0)
            throw_py();
        source = copy.data();
    }
    const size_t count = size_t(width) * size_t(height) * 4 * pixels.faces;
    pixels.rgba.resize(count);
    if (bytes) {
        std::memcpy(pixels.rgba.data(), source, count);
        return pixels;
    }
    // Floats are 0..1 values in the declared transfer (srgb or linear), quantized as they are.
    const char *in = static_cast<const char *>(source);
    for (size_t i = 0; i < count; ++i) {
        float value;
        std::memcpy(&value, in + i * sizeof(float), sizeof(float));
        if (!std::isfinite(value))
            raise(PyExc_ValueError, "pixels must be finite");
        pixels.rgba[i] = uint8_t(std::lround(std::fmin(std::fmax(value, 0.0f), 1.0f) * 255.0f));
    }
    return pixels;
}

// ---------------------------------------------------------------------------------------------------------------------
// Snapshots

// 'game' and 'file' textures: the size a binding viewer resolved lives in its own atomic (packed width << 16 |
// height, 0 unresolved), so publishing it does not change the revision.
TextureContent lazy_content(TextureContent::Kind kind, std::string source, int width = 0, int height = 0) {
    TextureContent content{kind, std::move(source)};
    content.width = width;
    content.height = height;
    content.gameSize = std::make_shared<std::atomic<std::uint32_t>>(std::uint32_t(width) << 16 | std::uint32_t(height));
    return content;
}

// "<...>/materials/models/x/body.vtf" -> "models/x/body" (the name a VMT uses); empty without a materials folder.
std::string material_name(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    size_t at = lower.rfind("/materials/");
    at = at != std::string::npos ? at + 11 : lower.rfind("materials/", 0) == 0 ? 10 : std::string::npos;
    if (at == std::string::npos)
        return {};
    path.erase(0, at);
    if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".vtf") == 0)
        path.resize(path.size() - 4);
    return path;
}

// Replaces the snapshot with `next` (a new revision). A viewer may publish a resolved size meanwhile: retry on top.
void publish(TextureState &state, TextureContent next) {
    auto current = state.asset->load();
    std::shared_ptr<const TextureContent> replacement;
    do {
        next.revision = current->revision + 1;
        replacement = std::make_shared<const TextureContent>(next);
    } while (!state.asset->compare_exchange_weak(current, replacement));
}

PyObject *new_texture(TextureContent content, std::string name, Options options) {
    content.revision = 1;
    Ref object = Ref::check(PyType_GenericAlloc(TextureType, 0));
    auto *self = reinterpret_cast<TextureObject *>(object.get());
    self->state = new TextureState{std::make_shared<hlmv::TextureAsset>(std::make_shared<const TextureContent>(std::move(content))),
                                   std::move(name), options};
    return object.release();
}

// An in-memory texture ('vtf' or 'pixels') encoded from pixels; bytes, size and srgb come from the encoding.
TextureContent encoded_content(TextureContent::Kind kind, const std::string &name, const Pixels &pixels,
                               const Options &options) {
    Encoded encoded = encode(pixels, options, IMAGE_FORMAT_RGBA8888, options.mipmaps);
    return {kind, name, std::make_shared<const std::string>(std::move(encoded.bytes)), options.srgb, encoded.width,
            encoded.height};
}

// Runs f(), turning file errors into OSError.
template<class F>
auto file_io(F &&f) -> decltype(f()) {
    try {
        return f();
    } catch (const std::runtime_error &e) {
        raise(PyExc_OSError, "%s", e.what());
    }
}
// The VTF data of a texture: its snapshot's bytes, or the file of a 'file' texture.
std::shared_ptr<const std::string> vtf_data(const TextureContent &content) {
    if (content.bytes)
        return content.bytes;
    if (content.kind == TextureContent::Kind::File)
        return file_io([&] { return content.fileBytes(); });
    raise(PyExc_ValueError, "a 'game' texture is resolved by the viewer that binds it and has no data here");
}

// Shared with the snapshot (no copy) unless the VTF is encoded again (another format, or mipmaps=False).
std::shared_ptr<const std::string> vtf_bytes(TextureState &state, std::optional<VTFImageFormat> format, bool mipmaps) {
    const auto content = state.asset->load();
    auto data = vtf_data(*content);
    if (!format && mipmaps)
        return data;
    Decoded decoded = decode(*data);
    return std::make_shared<const std::string>(encode(decoded.pixels, decoded.options,
                                                      format.value_or(decoded.format),
                                                      mipmaps && decoded.options.mipmaps).bytes);
}


std::optional<VTFImageFormat> format_arg(const Args &a, size_t i) {
    if (!a.has(i))
        return std::nullopt;
    const int value = Conv<int>::from(a[i], a.name(i));
    if (value < 0 || value >= IMAGE_FORMAT_COUNT)
        raise(PyExc_ValueError, "invalid image format %d", value);
    return VTFImageFormat(value);
}

void write_vtf(TextureState &state, const std::string &path, std::optional<VTFImageFormat> format, bool mipmaps) {
    const auto bytes = vtf_bytes(state, format, mipmaps);
    file_io([&] { WriteAssetFile(path, *bytes); });
}

// ---------------------------------------------------------------------------------------------------------------------
// Texture

PyObject *Texture_from_file(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_file", args, kwargs, {"path"}, 1, 1);
        auto path = fs_path(a[0], "path", false);
        auto name = material_name(path);
        auto content = lazy_content(TextureContent::Kind::File, std::move(path));
        content.lazyFile = std::make_shared<std::atomic<std::shared_ptr<const std::string>>>();
        return new_texture(std::move(content), std::move(name), {});
    });
}

PyObject *Texture_from_game(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_game", args, kwargs, {"name"}, 1, 1);
        return preview_game_texture(Conv<std::string>::from(a[0], "name"));
    });
}

PyObject *Texture_from_vtf_bytes(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_vtf_bytes", args, kwargs, {"data", "name"}, 1, 1);
        std::shared_ptr<const std::string> data;
        {
            Buffer buffer(a[0], PyBUF_SIMPLE);
            if (!buffer.ok)
                throw_py();
            data = std::make_shared<const std::string>(static_cast<const char *>(buffer.view.buf),
                                                       size_t(buffer.view.len));
        }
        VTFLib::CVTFFile file;
        load(file, *data);
        auto name = a.get<std::string>(1);
        return new_texture({TextureContent::Kind::Vtf, name, std::move(data), (file.GetFlags() & TEXTUREFLAGS_SRGB) != 0,
                            int(file.GetWidth()), int(file.GetHeight())},
                           name, options_of(file));
    });
}

PyObject *Texture_from_pixels(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("from_pixels", args, kwargs, {"pixels", "name", "srgb", "normal", "clamp_s", "clamp_t", "mipmaps"}, 1,
               1);
        const Pixels pixels = read_pixels(a[0]);
        Options options;
        options.srgb = a.get<bool>(2, true);
        options.normal = a.get<bool>(3, false);
        options.clamp_s = a.get<bool>(4, false);
        options.clamp_t = a.get<bool>(5, false);
        options.mipmaps = a.get<bool>(6, true);
        auto name = a.get<std::string>(1);
        return new_texture(encoded_content(TextureContent::Kind::Pixels, name, pixels, options), name, options);
    });
}

PyObject *Texture_update(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("update", args, kwargs, {"pixels"}, 1, 1);
        auto &state = state_of(object);
        const auto kind = state.asset->load()->kind;
        if (kind != TextureContent::Kind::Pixels && kind != TextureContent::Kind::Vtf)
            raise(PyExc_TypeError, "only textures made from pixels or VTF data can be updated");
        const Pixels pixels = read_pixels(a[0]);
        publish(state, encoded_content(kind, state.name, pixels, state.options));
        Py_RETURN_NONE;
    });
}

PyObject *Texture_reload(PyObject *object, PyObject *) {
    return guarded([&]() -> PyObject * {
        auto &state = state_of(object);
        const auto content = state.asset->load();
        if (content->kind == TextureContent::Kind::Game) {
            publish(state, lazy_content(content->kind, content->source));
        } else if (content->kind == TextureContent::Kind::File) {
            auto data = file_io([&] {
                return std::make_shared<const std::string>(ReadAssetFile(content->source, kMaxVtfBytes));
            });
            VTFLib::CVTFFile file;
            load(file, *data);
            auto next = lazy_content(content->kind, content->source, int(file.GetWidth()), int(file.GetHeight()));
            next.bytes = std::move(data);
            next.srgb = (file.GetFlags() & TEXTUREFLAGS_SRGB) != 0;
            publish(state, std::move(next));
        } else {
            raise(PyExc_TypeError, "only 'file' and 'game' textures can be reloaded");
        }
        Py_RETURN_NONE;
    });
}

PyObject *Texture_to_vtf_bytes(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("to_vtf_bytes", args, kwargs, {"format", "mipmaps"}, 0, 0);
        const auto bytes = vtf_bytes(state_of(object), format_arg(a, 0), a.get<bool>(1, true));
        return PyBytes_FromStringAndSize(bytes->data(), Py_ssize_t(bytes->size()));
    });
}

PyObject *Texture_save(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("save", args, kwargs, {"path", "format", "mipmaps"}, 1, 1);
        write_vtf(state_of(object), fs_path(a[0], "path", false), format_arg(a, 1), a.get<bool>(2, true));
        Py_RETURN_NONE;
    });
}

PyObject *Texture_name_get(PyObject *object, void *) {
    return guarded([&]() -> PyObject * { return Conv<std::string>::to(state_of(object).name); });
}

int Texture_name_set(PyObject *object, PyObject *value, void *) {
    return guarded([&]() -> int {
        if (!value)
            raise(PyExc_TypeError, "name cannot be deleted");
        state_of(object).name = Conv<std::string>::from(value, "name");
        return 0;
    });
}

PyObject *Texture_kind(PyObject *object, void *) {
    switch (state_of(object).asset->load()->kind) {
        case TextureContent::Kind::File: return PyUnicode_FromString("file");
        case TextureContent::Kind::Game: return PyUnicode_FromString("game");
        case TextureContent::Kind::Vtf: return PyUnicode_FromString("vtf");
        case TextureContent::Kind::Pixels: break;
    }
    return PyUnicode_FromString("pixels");
}

PyObject *Texture_revision(PyObject *object, void *) {
    return PyLong_FromUnsignedLongLong(state_of(object).asset->load()->revision);
}

int dimension(PyObject *object, bool height) {
    const auto content = state_of(object).asset->load();
    if (const int size = height ? content->height : content->width)
        return size;
    const std::uint32_t packed = content->gameSize ? content->gameSize->load() : 0;
    return int(height ? packed & 0xffff : packed >> 16);
}
PyObject *size_or_none(int size) { return size ? PyLong_FromLong(size) : Py_NewRef(Py_None); }
PyObject *Texture_width(PyObject *object, void *) { return size_or_none(dimension(object, false)); }
PyObject *Texture_height(PyObject *object, void *) { return size_or_none(dimension(object, true)); }

void Texture_dealloc(PyObject *object) {
    delete reinterpret_cast<TextureObject *>(object)->state;
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

PyMethodDef texture_static_methods[] = {
    {"from_file", PYSMDL_METHOD(Texture_from_file), PYSMDL_KW | METH_STATIC,
     "from_file(path: StrPath) -> Texture\n--\n\n"
     "A VTF file, read when the texture is first bound and again by reload(). The name is taken from the path"
     " below a materials folder (\"<game>/materials/models/x/body.vtf\" -> \"models/x/body\"), else empty."},
    {"from_game", PYSMDL_METHOD(Texture_from_game), PYSMDL_KW | METH_STATIC,
     "from_game(name: str) -> Texture\n--\n\n"
     "A game texture (\"models/x/body\": no materials/ prefix, no .vtf) resolved through the game filesystem of the"
     " viewer that binds it; the same object may resolve differently per viewer."},
    {"from_vtf_bytes", PYSMDL_METHOD(Texture_from_vtf_bytes), PYSMDL_KW | METH_STATIC,
     "from_vtf_bytes(data: Buffer, *, name: str = '') -> Texture\n--\n\n"
     "A texture from VTF file contents (ValueError when they are not a valid VTF)."},
    {"from_pixels", PYSMDL_METHOD(Texture_from_pixels), PYSMDL_KW | METH_STATIC,
     "from_pixels(pixels: NDArray, *, name: str = '', srgb: bool = True, normal: bool = False, clamp_s: bool = False,"
     " clamp_t: bool = False, mipmaps: bool = True) -> Texture\n--\n\n"
     "A texture from (H, W, 4) uint8 or float32 pixels, top row first; (6, H, W, 4) with square faces is a cube map in"
     " VTF face order (+X, -X, +Y, -Y, +Z, -Z). Floats are 0..1 values in the declared color space (srgb or linear),"
     " clamped and quantized to 8 bits. The image is encoded once, as VTF RGBA8888 with the srgb/normal/clamp flags,"
     " at exactly its size (not rounded to a power of two, which only the game needs; up to 65535)."},
    {nullptr, nullptr, 0, nullptr},
};

PyMethodDef texture_methods[] = {
    {"update", PYSMDL_METHOD(Texture_update), PYSMDL_KW,
     "update(pixels: NDArray) -> None\n--\n\n"
     "Replace the content of a 'pixels' or 'vtf' texture (the size may change) with the options it was made with;"
     " bound viewers upload it again."},
    {"reload", PYSMDL_METHOD(Texture_reload), METH_NOARGS,
     "reload() -> None\n--\n\nRead a 'file' texture again, or resolve a 'game' texture again."},
    {"to_vtf_bytes", PYSMDL_METHOD(Texture_to_vtf_bytes), PYSMDL_KW,
     "to_vtf_bytes(*, format: ImageFormat | int | None = None, mipmaps: bool = True) -> bytes\n--\n\n"
     "The VTF file contents. As is by default (no copy of the stored data); another ImageFormat or mipmaps=False"
     " (drop the mip levels) encodes every frame, face or slice again. ValueError when the layout can't be encoded"
     " (frames together with faces; mipmaps of a volume texture); a legacy sphere map face is dropped."},
    {"save", PYSMDL_METHOD(Texture_save), PYSMDL_KW,
     "save(path: StrPath, *, format: ImageFormat | int | None = None, mipmaps: bool = True) -> None\n--\n\n"
     "Write to_vtf_bytes() to a file atomically (temporary file, then rename)."},
    {nullptr, nullptr, 0, nullptr},
};

PyGetSetDef texture_attributes[] = {
    {"name", Texture_name_get, Texture_name_set,
     const_cast<char *>("str\n--\n\nGame-relative name written into a VMT ('' when unnamed)."), nullptr},
    {"kind", Texture_kind, nullptr, const_cast<char *>("str\n--\n\n'file', 'game', 'vtf' or 'pixels'."), nullptr},
    {"revision", Texture_revision, nullptr,
     const_cast<char *>("int\n--\n\nIncreases on every content change."), nullptr},
    {"width", Texture_width, nullptr,
     const_cast<char *>("int | None\n--\n\nNone until a 'file' texture is read or a 'game' texture is resolved."),
     nullptr},
    {"height", Texture_height, nullptr,
     const_cast<char *>("int | None\n--\n\nNone until a 'file' texture is read or a 'game' texture is resolved."),
     nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

PyType_Slot texture_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(Texture_dealloc)},
    {Py_tp_methods, nullptr},
    {Py_tp_getset, texture_attributes},
    {Py_tp_doc, const_cast<char *>("A texture source; the object is the identity, the content may change. Viewers"
                                   " upload it per OpenGL context, keyed by (texture, revision).")},
    {0, nullptr},
};
PyType_Spec texture_spec = {"pylib.studiomdl.Texture", sizeof(TextureObject), 0, Py_TPFLAGS_DEFAULT, texture_slots};

} // namespace

std::shared_ptr<hlmv::TextureAsset> preview_texture(PyObject *object) {
    if (!TextureType || !PyObject_TypeCheck(object, TextureType))
        return {};
    return state_of(object).asset;
}

std::string preview_texture_name(PyObject *object) {
    return TextureType && PyObject_TypeCheck(object, TextureType) ? state_of(object).name : std::string();
}

PyObject *preview_game_texture(std::string_view name) {
    return new_texture(lazy_content(TextureContent::Kind::Game, std::string(name)), std::string(name), {});
}

PyObject *preview_texture_save(PyObject *object, std::string_view path) {
    if (!TextureType || !PyObject_TypeCheck(object, TextureType))
        raise(PyExc_TypeError, "expected a Texture, not %.100s", type_name(object));
    write_vtf(state_of(object), std::string(path), std::nullopt, true);
    Py_RETURN_NONE;
}

int init_preview_texture(PyObject *module) {
    return guarded([&] {
        // Static methods are typed here: typed_members would mark them as bound.
        for (PyMethodDef *def = texture_static_methods; def->ml_name; ++def)
            def->ml_doc = typed_method_doc(std::string("Texture.") + def->ml_name, def->ml_doc, false);
        if (typed_members("Texture", texture_methods, texture_attributes) < 0)
            throw_py();
        std::vector<PyMethodDef> methods;
        for (const auto *list: {texture_static_methods, texture_methods})
            for (const PyMethodDef *def = list; def->ml_name; ++def)
                methods.push_back(*def);
        methods.push_back({nullptr, nullptr, 0, nullptr});
        static std::vector<PyMethodDef> stored;
        stored = std::move(methods);
        texture_slots[1].pfunc = stored.data();
        Ref type = Ref::check(PyType_FromSpec(&texture_spec));
        TextureType = reinterpret_cast<PyTypeObject *>(type.get());
        if (PyModule_AddObjectRef(module, "Texture", type.get()) < 0)
            throw_py();
        type.release(); // TextureType stays alive for the module's lifetime
        return 0;
    });
}

} // namespace pysmdl
