#include "modules/studiomdl/bind.h"
#include "compiled_preview.h"

#ifdef PYLIB_WITH_PREVIEW_SHADER
#include "preview_material.h"
#include "sfm_preview_material.h"
#include "tier1_v2/string_utils.hpp"
#include "togl/vcs.h"
#include "tier1_v2/path_utils.hpp"
#endif

#include <stdexcept>

namespace pysmdl {
namespace {

struct PreviewObject {
    PyObject_HEAD
    CompiledPreview *preview;
    PyObject *numpy;
    PyObject *attributes;
    bool busy;
};

class Buffer {
public:
    Buffer(PyObject *object, int flags) {
        if (PyObject_GetBuffer(object, &view, flags) < 0)
            throw_py();
    }
    ~Buffer() { PyBuffer_Release(&view); }
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    Py_buffer view{};
};

struct ReleaseGil {
    PyThreadState *state = PyEval_SaveThread();
    ~ReleaseGil() { PyEval_RestoreThread(state); }
};

void set_item(PyObject *tuple, size_t index, PyObject *value) {
    if (!value || PyTuple_SetItem(tuple, Py_ssize_t(index), value) < 0)
        throw_py();
}

template<class Range, class Convert>
PyObject *tuple_of(const Range &range, Convert convert) {
    Ref tuple = Ref::check(PyTuple_New(Py_ssize_t(range.size())));
    size_t index = 0;
    for (const auto &value: range)
        set_item(tuple.get(), index++, convert(value));
    return tuple.release();
}

PyObject *string_tuple(const std::vector<std::string> &strings) {
    return tuple_of(strings, [](const std::string &value) { return Conv<std::string>::to(value); });
}

template<class Fill>
PyObject *array(PreviewObject *self, std::initializer_list<size_t> shape, const char *dtype, Fill fill) {
    Ref dimensions = Ref::check(tuple_of(shape, [](size_t size) { return PyLong_FromSize_t(size); }));
    Ref result = Ref::check(PyObject_CallMethod(self->numpy, "empty", "Os", dimensions.get(), dtype));
    Buffer buffer(result.get(), PyBUF_WRITABLE);
    fill(buffer.view.buf);
    return result.release();
}

PyObject *vertex_array(PreviewObject *self, std::span<const Vertex> vertices, int width, const auto &component) {
    return array(self, {vertices.size(), size_t(width)}, "float32", [&](void *ptr) {
        auto *out = static_cast<float *>(ptr);
        for (const auto &vertex: vertices) {
            std::memcpy(out, component(vertex), width * sizeof(float));
            out += width;
        }
    });
}

void set_attr(PreviewObject *self, const char *name, PyObject *value) {
    Ref ref = Ref::check(value);
    if (PyDict_SetItemString(self->attributes, name, ref.get()) < 0)
        throw_py();
}

void snapshot(PreviewObject *self) {
    const auto &m = self->preview->mesh();
    set_attr(self, "positions", vertex_array(self, m.vertices, 3, [](const Vertex &v) { return v.position; }));
    set_attr(self, "normals", vertex_array(self, m.vertices, 3, [](const Vertex &v) { return v.normal; }));
    set_attr(self, "uvs", vertex_array(self, m.vertices, 2, [](const Vertex &v) { return v.uv; }));
    set_attr(self, "indices", array(self, {m.indices.size() / 3, 3}, "uint32", [&](void *ptr) {
        std::memcpy(ptr, m.indices.data(), m.indices.size() * sizeof(uint32_t));
    }));
    set_attr(self, "ranges", tuple_of(m.batches, [](const MeshBatch &batch) {
        return Py_BuildValue("(iiiKK)", batch.bodyPart, batch.model, batch.texture,
                             static_cast<unsigned long long>(batch.first / 3),
                             static_cast<unsigned long long>(batch.count / 3));
    }));
    set_attr(self, "material_slots", tuple_of(m.batches, [](const MeshBatch &batch) { return PyLong_FromLong(batch.slot); }));
    set_attr(self, "range_eyeballs", tuple_of(m.batches, [](const MeshBatch &batch) { return PyLong_FromLong(batch.eyeball); }));
    Ref bodyparts = Ref::check(PyTuple_New(Py_ssize_t(m.info.bodyParts.size())));
    for (size_t i = 0; i < m.info.bodyParts.size(); ++i) {
        Ref name = Ref::check(Conv<std::string>::to(m.info.bodyParts[i]));
        Ref models = Ref::check(string_tuple(m.info.bodyModels[i]));
        set_item(bodyparts.get(), i, PyTuple_Pack(2, name.get(), models.get()));
    }
    set_attr(self, "bodyparts", bodyparts.release());
    set_attr(self, "materials", string_tuple(m.textures));
    set_attr(self, "material_paths", string_tuple(m.materialPaths));
    const size_t slots = m.skinRefs;
    Ref skins = Ref::check(PyTuple_New(Py_ssize_t(slots ? m.skinTable.size() / slots : 0)));
    for (size_t i = 0; slots && i < m.skinTable.size(); i += slots) {
        set_item(skins.get(), i / slots, tuple_of(std::span(m.skinTable).subspan(i, slots), [](int16_t value) {
            return PyLong_FromLong(value);
        }));
    }
    set_attr(self, "skins", skins.release());
    set_attr(self, "bone_names", string_tuple(m.info.bones));
    set_attr(self, "bone_parents", tuple_of(m.boneParents, [](int value) { return PyLong_FromLong(value); }));
    set_attr(self, "bind_pose", array(self, {m.bones.size(), 3, 4}, "float32", [&](void *ptr) {
        auto *out = static_cast<float *>(ptr);
        for (const auto &matrix: m.bones) {
            std::memcpy(out, matrix.Base(), 12 * sizeof(float));
            out += 12;
        }
    }));
    set_attr(self, "controllers", tuple_of(m.flex.controllers, [](const FlexController &controller) {
        Ref name = Ref::check(Conv<std::string>::to(controller.name));
        return Py_BuildValue("(Odd)", name.get(), double(controller.min), double(controller.max));
    }));
    set_attr(self, "skinned", PyBool_FromLong(!m.weights.empty()));
}

PyObject *Preview_new(PyTypeObject *type, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("CompiledPreview", args, kwargs, {"path"}, 1, 1);
        const auto path = fs_path(a[0], "path", false);
        Ref object = Ref::check(PyType_GenericAlloc(type, 0));
        auto *self = reinterpret_cast<PreviewObject *>(object.get());
        try {
            self->preview = new CompiledPreview(path);
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_IO, e.what(), path);
            throw_py();
        }
        self->numpy = Ref::check(PyImport_ImportModule("numpy")).release();
        self->attributes = Ref::check(PyDict_New()).release();
        snapshot(self);
        return object.release();
    });
}

void Preview_dealloc(PyObject *object) {
    auto *self = reinterpret_cast<PreviewObject *>(object);
    delete self->preview;
    Py_XDECREF(self->numpy);
    Py_XDECREF(self->attributes);
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

PyObject *Preview_attr(PyObject *object, void *name) {
    auto *self = reinterpret_cast<PreviewObject *>(object);
    return Py_XNewRef(PyDict_GetItemString(self->attributes, static_cast<const char *>(name)));
}

template<class T>
std::vector<T> read_input(PreviewObject *self, PyObject *object, const char *name, std::initializer_list<size_t> shape) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (!object || object == Py_None)
        return {};
    Ref contiguous = Ref::check(PyObject_CallMethod(self->numpy, "ascontiguousarray", "Os", object, "float32"));
    Buffer buffer(contiguous.get(), PyBUF_ND);
    if (buffer.view.ndim != int(shape.size()))
        raise(PyExc_ValueError, "%s has the wrong rank", name);
    size_t axis = 0;
    for (size_t size: shape)
        if (buffer.view.shape[axis++] != Py_ssize_t(size))
            raise(PyExc_ValueError, "%s has the wrong shape", name);
    std::vector<T> values(*shape.begin());
    if (!values.empty())
        std::memcpy(values.data(), buffer.view.buf, values.size() * sizeof(T));
    return values;
}

PyObject *Preview_deform(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<PreviewObject *>(object);
        Args a("deform", args, kwargs, {"bone_to_model", "controllers", "material_vertices"}, 0, 3);
        const bool material_vertices = a[2] && Conv<bool>::from(a[2], "material_vertices");
        const auto &mesh = self->preview->mesh();
        static_assert(sizeof(matrix3x4_t) == 12 * sizeof(float));
        auto pose = read_input<matrix3x4_t>(self, a[0], "bone_to_model", {mesh.bones.size(), 3, 4});
        auto controls = read_input<float>(self, a[1], "controllers", {mesh.flex.controllers.size()});
        if (self->busy)
            raise(PyExc_RuntimeError, "preview is already deforming");
        self->busy = true;
        struct EndDeform {
            PreviewObject *self;
            ~EndDeform() { self->busy = false; }
        } end{self};
        std::span<const Vertex> vertices;
        try {
            ReleaseGil unlocked;
            vertices = self->preview->deform(pose, controls);
        } catch (const std::invalid_argument &e) {
            set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what());
            throw_py();
        }
        Ref positions = Ref::check(vertex_array(self, vertices, 3, [](const Vertex &v) { return v.position; }));
        Ref normals = Ref::check(vertex_array(self, vertices, 3, [](const Vertex &v) { return v.normal; }));
        if (material_vertices) {
            Ref tangents = Ref::check(vertex_array(self, vertices, 4, [](const Vertex &v) { return v.tangent; }));
            Ref wrinkles = Ref::check(array(self, {vertices.size()}, "float32", [&](void *ptr) {
                auto *out = static_cast<float *>(ptr);
                for (const auto &vertex : vertices)
                    *out++ = vertex.wrinkle;
            }));
            return PyTuple_Pack(4, positions.get(), normals.get(), tangents.get(), wrinkles.get());
        }
        return PyTuple_Pack(2, positions.get(), normals.get());
    });
}

PyObject *Preview_eyes(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<PreviewObject *>(object);
        Args a("eyes", args, kwargs, {"bone_to_model", "camera", "eye_look"}, 0, 3);
        auto pose = read_input<matrix3x4_t>(self, a[0], "bone_to_model", {self->preview->mesh().bones.size(), 3, 4});
        const auto point = read_input<std::array<float, 3>>(self, a[1], "camera", {1, 3});
        const bool eyeLook = a.get<bool>(2, false);
        std::vector<EyeballPosition> eyes;
        try {
            eyes = self->preview->eyes(pose, point.empty() ? std::nullopt
                                                           : std::optional(Vector(point[0][0], point[0][1], point[0][2])),
                                       eyeLook);
        } catch (const std::invalid_argument &e) {
            set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what());
            throw_py();
        }
        return array(self, {eyes.size(), 4, 4}, "float32", [&](void *ptr) {
            auto *out = static_cast<float *>(ptr);
            for (const auto &eye : eyes)
                for (const auto &row : {eye.origin, eye.up, eye.irisU, eye.irisV})
                    for (const float value : {row.x, row.y, row.z, row.w})
                        *out++ = value;
        });
    });
}

PyObject *Preview_set_eyeball(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<PreviewObject *>(object);
        Args a("set_eyeball", args, kwargs, {"eyeball", "bone", "position", "diameter", "z_angle", "pupil_scale"}, 4, 6);
        const auto eyeball = a.get<int>(0), bone = a.get<int>(1);
        const auto position = Conv<std::array<float, 3>>::from(a[2], "position");
        const float diameter = a.get<float>(3), zAngle = a.get<float>(4, 0.f), pupilScale = a.get<float>(5, 1.f);
        if (eyeball < 0)
            raise(PyExc_IndexError, "eyeball index out of range");
        try {
            self->preview->setEyeball(size_t(eyeball), bone, Vector(position[0], position[1], position[2]), diameter,
                                      zAngle, pupilScale);
        } catch (const std::invalid_argument &e) {
            set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what());
            throw_py();
        } catch (const std::out_of_range &e) {
            set_smdl_error(SMDL_ERROR_OUT_OF_RANGE, e.what());
            throw_py();
        }
        Py_RETURN_NONE;
    });
}

PyObject *Preview_set_max_eye_deflection(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<PreviewObject *>(object);
        Args a("set_max_eye_deflection", args, kwargs, {"cosine"}, 1, 1);
        const float cosine = a.get<float>(0);
        try {
            self->preview->setMaxEyeDeflection(cosine);
        } catch (const std::invalid_argument &e) {
            set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what());
            throw_py();
        }
        Py_RETURN_NONE;
    });
}

#define PREVIEW_ATTR(name, type) {#name, Preview_attr, nullptr, type "\n--\n\n", const_cast<char *>(#name)}
PyGetSetDef preview_attributes[] = {
    PREVIEW_ATTR(positions, "NDArray"),
    PREVIEW_ATTR(normals, "NDArray"),
    PREVIEW_ATTR(uvs, "NDArray"),
    PREVIEW_ATTR(indices, "NDArray"),
    PREVIEW_ATTR(ranges, "tuple[tuple[int, int, int, int, int], ...]"),
    PREVIEW_ATTR(material_slots, "tuple[int, ...]"),
    PREVIEW_ATTR(range_eyeballs, "tuple[int, ...]"),
    PREVIEW_ATTR(bodyparts, "tuple[tuple[str, tuple[str, ...]], ...]"),
    PREVIEW_ATTR(materials, "tuple[str, ...]"),
    PREVIEW_ATTR(material_paths, "tuple[str, ...]"),
    PREVIEW_ATTR(skins, "tuple[tuple[int, ...], ...]"),
    PREVIEW_ATTR(bone_names, "tuple[str, ...]"),
    PREVIEW_ATTR(bone_parents, "tuple[int, ...]"),
    PREVIEW_ATTR(bind_pose, "NDArray"),
    PREVIEW_ATTR(controllers, "tuple[tuple[str, float, float], ...]"),
    PREVIEW_ATTR(skinned, "bool"),
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};
#undef PREVIEW_ATTR

PyMethodDef preview_methods[] = {
    {"deform", PYSMDL_METHOD(Preview_deform), PYSMDL_KW,
     "deform(bone_to_model: NDArray | None = None, controllers: NDArray | None = None, material_vertices: bool = False)"
     " -> tuple[NDArray, NDArray] | tuple[NDArray, NDArray, NDArray, NDArray]\n--\n\n"
     "Return model-space positions and normals after applying compiled flexes and skinning."},
    {"eyes", PYSMDL_METHOD(Preview_eyes), PYSMDL_KW,
     "eyes(bone_to_model: NDArray | None = None, camera: NDArray | None = None, eye_look: bool = False) -> NDArray"
     "\n--\n\n"
     "Return (eyeballs, 4, 4) eye shader rows (origin, up, iris U, iris V) in model space. With the model-space camera"
     " (shape (1, 3)) the eyes aim like HLMV: 32 units along the eyes attachment (at the camera with eye_look, or"
     " without the attachment), turned by the eyes_rightleft / eyes_updown values of the last deform and clamped to"
     " the max eye deflection. Without a camera: along each eyeball's rest forward."},
    {"set_eyeball", PYSMDL_METHOD(Preview_set_eyeball), PYSMDL_KW,
     "set_eyeball(eyeball: int, bone: int, position: Vec3, diameter: float, z_angle: float = 0.0,"
     " pupil_scale: float = 1.0) -> None\n--\n\n"
     "Replace an eyeball (model order) in memory as studiomdl's `eyeball` compiles it: compiled bone index,"
     " model-space center, diameter, iris angle in degrees and pupil scale."},
    {"set_max_eye_deflection", PYSMDL_METHOD(Preview_set_max_eye_deflection), PYSMDL_KW,
     "set_max_eye_deflection(cosine: float) -> None\n--\n\n"
     "Set the eyes' max deflection cosine in memory ($maxeyedeflection's stored value; 0: the engine's 30 degrees)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot preview_slots[] = {
    {Py_tp_new, reinterpret_cast<void *>(Preview_new)},
    {Py_tp_dealloc, reinterpret_cast<void *>(Preview_dealloc)},
    {Py_tp_getset, preview_attributes},
    {Py_tp_methods, preview_methods},
    {Py_tp_doc, const_cast<char *>("CompiledPreview(path: StrPath)\n--\n\nRead a compiled model and its VVD/VTX companions.")},
    {0, nullptr},
};

#ifdef PYLIB_WITH_PREVIEW_SHADER
PyObject *load_preview_shader(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("load_preview_shader", args, kwargs, {"shader_dir", "half_lambert"}, 1, 2);
        const auto path = fs_path(a[0], "shader_dir", false);
        const bool half_lambert = a[1] && Conv<bool>::from(a[1], "half_lambert");
        std::array<std::string, 2> sources;
        try {
            ReleaseGil unlocked;
            sources = togl::LoadBlenderPreviewShader(vstd::paths::to_fs(path), half_lambert);
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_IO, e.what(), path);
            throw_py();
        }
        Ref vertex = Ref::check(Conv<std::string>::to(sources[0]));
        Ref fragment = Ref::check(Conv<std::string>::to(sources[1]));
        return PyTuple_Pack(2, vertex.get(), fragment.get());
    });
}

using ShaderParams = std::map<std::string, std::string, std::less<>>;

SfmPreviewMaterial plan_material(std::string_view shader, const ShaderParams &values, bool base_alpha,
                                 unsigned light_count) {
    try {
        return PlanSfmPreviewMaterial(shader, values, base_alpha, light_count);
    } catch (const std::invalid_argument &e) {
        raise(PyExc_ValueError, "%s", e.what());
    }
}

PyObject *combo_tuple(const ShaderCombo &c) {
    return Py_BuildValue("(sIIsIIO)", c.vs.c_str(), c.vsStatic, c.vsDynamic, c.ps.c_str(),
                         c.psStatic, c.psDynamic, c.wrinkle ? Py_True : Py_False);
}

PyObject *material_plan_dict(const SfmPreviewMaterial &plan) {
    Ref combo = Ref::check(combo_tuple(plan.combo));
    Ref textures = Ref::check(tuple_of(plan.textures, [](const SfmPreviewTexture &t) {
        const auto &color = t.fallback;
        return Py_BuildValue("(IsOOO(iiii))", t.unit, t.name.c_str(), t.srgb ? Py_True : Py_False,
                             t.cube ? Py_True : Py_False, t.opaqueAlpha ? Py_True : Py_False,
                             color.red(), color.green(), color.blue(), color.alpha());
    }));
    const auto constants = [](const auto &registers) {
        return Ref::check(tuple_of(registers, [](const auto &entry) {
            const auto &[index, v] = entry;
            return Py_BuildValue("(i(dddd))", index, double(v.x), double(v.y), double(v.z), double(v.w));
        }));
    };
    Ref vc = constants(plan.vc), pc = constants(plan.pc);
    Ref alpha = plan.alphaTest ? Ref::check(PyFloat_FromDouble(*plan.alphaTest)) : Ref(Py_NewRef(Py_None));
    const auto reg = [](const std::optional<int> &value) {
        return value ? Ref::check(PyLong_FromLong(*value)) : Ref(Py_NewRef(Py_None));
    };
    const auto rows = [](const std::vector<std::pair<int, int>> &values) {
        return Ref::check(tuple_of(values, [](const auto &v) { return Py_BuildValue("(ii)", v.first, v.second); }));
    };
    Ref camera = reg(plan.cameraPc), ambient = reg(plan.ambientPc), lights = reg(plan.lightsPc),
        luminance = reg(plan.luminancePc), occlusion = reg(plan.occlusionUnit), screen = reg(plan.screenPc), eye_vc = rows(plan.eyeVc), eye_pc = rows(plan.eyePc);
    return Py_BuildValue("{s:O,s:O,s:O,s:O,s:s,s:O,s:O,s:O,s:O,s:d,s:O,s:O,s:O,s:O,s:O,s:O,s:O,s:O,s:O}", "combo", combo.get(),
                         "textures", textures.get(), "vc", vc.get(), "pc", pc.get(), "blend", plan.blend,
                         "alpha_test", alpha.get(), "no_cull", plan.noCull ? Py_True : Py_False,
                         "ignore_z", plan.ignoreZ ? Py_True : Py_False, "decal", plan.decal ? Py_True : Py_False,
                         "alpha", double(plan.alpha), "base_opacity", plan.baseOpacity ? Py_True : Py_False,
                         "camera_pc", camera.get(), "ambient_pc", ambient.get(), "lights_pc", lights.get(),
                         "luminance_pc", luminance.get(), "occlusion_unit", occlusion.get(), "screen_pc", screen.get(),
                         "eye_vc", eye_vc.get(), "eye_pc", eye_pc.get());
}

PyObject *plan_preview_material(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("plan_preview_material", args, kwargs, {"shader", "params", "base_alpha", "light_count"}, 4, 4);
        const auto shader = Conv<std::string>::from(a[0], "shader");
        if (!PyDict_Check(a[1]))
            raise(PyExc_TypeError, "params must be a dict of VMT string values");
        ShaderParams values;
        Py_ssize_t pos = 0;
        PyObject *key, *value;
        while (PyDict_Next(a[1], &pos, &key, &value)) {
            auto name = Conv<std::string>::from(key, "VMT key");
            vstd::make_lower_ascii(name);
            values.try_emplace(std::move(name), Conv<std::string>::from(value, "VMT value"));
        }
        return material_plan_dict(plan_material(shader, values, Conv<bool>::from(a[2], "base_alpha"),
                                                Conv<uint32_t>::from(a[3], "light_count")));
    });
}

PyObject *shader_sources(const std::string &path, const ShaderCombo &combo) {
    togl::BlenderMaterialShader shader;
    try {
        ReleaseGil unlocked;
        shader = togl::LoadBlenderMaterialShader(vstd::paths::to_fs(path), combo);
    } catch (const std::runtime_error &e) {
        set_smdl_error(SMDL_ERROR_IO, e.what(), path);
        throw_py();
    }
    const Ref vertex = Ref::check(Conv<std::string>::to(shader.vertex)), fragment = Ref::check(Conv<std::string>::to(shader.fragment));
    const Ref varyings = Ref::check(string_tuple(shader.varyings)), lights = Ref::check(string_tuple(shader.lightUniforms));
    const Ref samplers = Ref::check(tuple_of(shader.samplers, [](const auto &sampler) {
        const auto [unit, cube] = sampler;
        const auto name = std::format("sampler{}", unit);
        return Py_BuildValue("(Iss)", unit, cube ? "FLOAT_CUBE" : "FLOAT_2D", name.c_str());
    }));
    return PyTuple_Pack(5, vertex.get(), fragment.get(), varyings.get(), samplers.get(), lights.get());
}

PyObject *load_preview_material_shader(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("load_preview_material_shader", args, kwargs, {"shader_dir", "combo"}, 2, 2);
        const auto path = fs_path(a[0], "shader_dir", false);
        if (!PyTuple_Check(a[1]) || PyTuple_Size(a[1]) != 7)
            raise(PyExc_TypeError, "combo must be the seven-element material plan tuple");
        const auto item = [&](int index) { return PyTuple_GetItem(a[1], index); };
        const auto id = [&](int index) { return Conv<uint32_t>::from(item(index), "combo ID"); };
        const ShaderCombo combo{Conv<std::string>::from(item(0), "vertex shader"), Conv<std::string>::from(item(3), "pixel shader"),
                                id(1), id(2), id(4), id(5), Conv<bool>::from(item(6), "wrinkle")};
        return shader_sources(path, combo);
    });
}

PyObject *load_material_shader(PyObject *, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("load_material_shader", args, kwargs, {"material", "shader_dir", "base_alpha", "light_count"}, 2, 2);
        const auto path = fs_path(a[1], "shader_dir", false);
        ShaderParams values;
        Ref objects = Ref::check(PyDict_New());
        const auto shader = preview_shader_parameters(a[0], values, objects.get());
        const auto plan = plan_material(shader, values, a.get<bool>(2), a.get<uint32_t>(3, 1));
        Ref result = Ref::check(material_plan_dict(plan));
        Ref bindings = Ref::check(PyDict_New());
        for (const auto &texture : plan.textures)
            if (auto *object = PyDict_GetItemString(objects.get(), texture.name.c_str())) {
                Ref unit = Ref::check(PyLong_FromUnsignedLong(texture.unit));
                if (PyDict_SetItem(bindings.get(), unit.get(), object) < 0)
                    throw_py();
            }
        Ref sources = Ref::check(shader_sources(path, plan.combo));
        const auto directory = vstd::paths::to_utf8(std::filesystem::weakly_canonical(vstd::paths::to_fs(path)));
        Ref key = Ref::check(Py_BuildValue("(ssO)", "sfm-blender-v1", directory.c_str(),
                                          PyDict_GetItemString(result.get(), "combo")));
        const auto &combo = plan.combo;
        const bool eyes = combo.vs == "eyes_vs30" || combo.vs == "eye_refract_vs30";
        const bool tangent = combo.vs == "phong_vs30" || combo.vs == "vertexlit_and_unlit_generic_bump_vs30";
        constexpr std::pair<const char *, const char *> inputs[] = {
            {"VEC3", "position"}, {"VEC2", "uv"}, {"VEC3", "normal"}, {"VEC4", "tangent"}, {"FLOAT", "wrinkle"},
        };
        const size_t input_count = eyes ? 2 : 3 + size_t(tangent) + size_t(combo.wrinkle);
        Ref attributes = Ref::check(tuple_of(std::span(inputs).first(input_count), [](const auto &input) {
            return Py_BuildValue("(ss)", input.first, input.second);
        }));
        // Full SM3 register banks let the host reuse one uniform buffer layout across combos.
        Ref uniforms = Ref::check(Py_BuildValue("(sss)", "SfmConstants", "sfm",
                                               "struct SfmConstants { vec4 vc[256]; vec4 pc[224]; };"));
        Ref output = Ref::check(Py_BuildValue("(Iss)", 0u, "VEC4", "fragColor"));
        if (PyDict_SetItemString(result.get(), "shader_key", key.get()) < 0 ||
            PyDict_SetItemString(result.get(), "texture_objects", bindings.get()) < 0 ||
            PyDict_SetItemString(result.get(), "vertex_inputs", attributes.get()) < 0 ||
            PyDict_SetItemString(result.get(), "uniform_block", uniforms.get()) < 0 ||
            PyDict_SetItemString(result.get(), "fragment_output", output.get()) < 0)
            throw_py();
        constexpr const char *names[]{"vertex", "fragment", "varyings", "samplers", "light_uniforms"};
        for (Py_ssize_t i = 0; i < std::size(names); ++i)
            if (PyDict_SetItemString(result.get(), names[i], PyTuple_GetItem(sources.get(), i)) < 0)
                throw_py();
        return result.release();
    });
}

PyMethodDef shader_methods[] = {
    {"load_material_shader", PYSMDL_METHOD(load_material_shader), PYSMDL_KW,
     "load_material_shader(material: Material, shader_dir: StrPath, *, base_alpha: bool = False, light_count: int = 1)"
     " -> dict[str, object]\n--\n\n"
     "Select an SFM combo for a Material and return Blender GLSL, resource bindings, draw state, and a hashable "
     "shader_key scoped to the archive directory. Invalidate cached programs if the archives change in place. "
     "Resolve Patch includes first; base_alpha describes the base texture. "
     "vertex_inputs lists (type, name), uniform_block is (type, name, typedef GLSL), and fragment_output is "
     "(location, type, name). Varyings are smooth VEC4; light_uniforms are INT. texture_objects maps sampler units "
     "to attached Texture objects."},
    {"plan_preview_material", PYSMDL_METHOD(plan_preview_material), PYSMDL_KW,
     "plan_preview_material(shader: str, params: dict[str, str], base_alpha: bool, light_count: int) -> dict[str, object]\n--\n\n"
     "Resolve a Source VMT into SFM shader combos, GPU resources, and render state."},
    {"load_preview_material_shader", PYSMDL_METHOD(load_preview_material_shader), PYSMDL_KW,
     "load_preview_material_shader(shader_dir: StrPath, combo: tuple[str, int, int, str, int, int, bool])"
     " -> tuple[str, str, tuple[str, ...], tuple[tuple[int, str, str], ...], tuple[str, ...]]\n--\n\n"
     "Return shader bodies, varying names, samplers and light uniform names for Blender."},
    {"load_preview_shader", PYSMDL_METHOD(load_preview_shader), PYSMDL_KW,
     "load_preview_shader(shader_dir: StrPath, half_lambert: bool = False) -> tuple[str, str]\n--\n\n"
     "Return Blender vertex and fragment shader bodies for opaque SFM VertexLitGeneric."},
    {nullptr, nullptr, 0, nullptr},
};
#endif
PyType_Spec preview_spec = {"pylib.studiomdl.CompiledPreview", sizeof(PreviewObject), 0, Py_TPFLAGS_DEFAULT, preview_slots};
}

int init_compiled_preview(PyObject *module) {
    return guarded([&] {
        add_typing("CompiledPreview.__new__", "(path: StrPath) -> CompiledPreview");
        if (typed_members("CompiledPreview", preview_methods, preview_attributes) < 0)
            return -1;
#ifdef PYLIB_WITH_PREVIEW_SHADER
        if (typed_members("", shader_methods, nullptr) < 0 || PyModule_AddFunctions(module, shader_methods) < 0)
            return -1;
#endif
        Ref type = Ref::check(PyType_FromSpec(&preview_spec));
        return PyModule_AddObjectRef(module, "CompiledPreview", type.get());
    });
}
}
