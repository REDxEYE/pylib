#include "modules/studiomdl/bind.h"
#include "headless_viewer.h"
#include "preview_material.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>
#include <optional>
#include <stdexcept>

namespace pysmdl {
namespace {

struct ViewerObject {
    PyObject_HEAD
    HeadlessViewer *viewer;
    PyObject *numpy;
    std::vector<std::pair<std::string, Ref>> *materialSlots;
};

struct FrameObject {
    PyObject_HEAD
    std::future<HeadlessViewer::Frame> *future;
    std::optional<HeadlessViewer::Frame> *frame;
    PyObject *numpy;
};

PyTypeObject *FrameType = nullptr;

// Steals `item` into list/tuple slot `index` (limited API: no SET_ITEM macros).
void put(PyObject *sequence, Py_ssize_t index, PyObject *item) {
    if (!item || (PyList_Check(sequence) ? PyList_SetItem(sequence, index, item) : PyTuple_SetItem(sequence, index, item)) < 0)
        throw_py();
}

struct ReleaseGil {
    PyThreadState *state = PyEval_SaveThread();
    ~ReleaseGil() { PyEval_RestoreThread(state); }
};

// Calls that also update Python slot references keep the GIL for the whole operation.
template<bool Unlock = true, class F>
auto call(F f) -> decltype(f()) {
    try {
        if constexpr (Unlock) {
            ReleaseGil unlocked;
            return f();
        } else {
            return f();
        }
    } catch (const std::invalid_argument &e) {
        set_smdl_error(SMDL_ERROR_INVALID_ARGUMENT, e.what());
    } catch (const std::out_of_range &e) {
        set_smdl_error(SMDL_ERROR_OUT_OF_RANGE, e.what());
    }
    throw_py();
}

ViewerObject *viewer_of(PyObject *object) { return reinterpret_cast<ViewerObject *>(object); }

// Any array-like of numbers as `columns` values per row: float32 or uint32 (C contiguous copy).
template<class T>
std::vector<T> rows_of(PyObject *numpy, PyObject *object, size_t columns, const char *name, size_t rows = 0) {
    Ref array = Ref::check(PyObject_CallMethod(numpy, "ascontiguousarray", "Os", object,
                                               std::is_same_v<T, float> ? "float32" : "uint32"));
    Py_buffer view{};
    if (PyObject_GetBuffer(array.get(), &view, PyBUF_C_CONTIGUOUS) < 0)
        throw_py();
    const size_t count = size_t(view.len) / sizeof(T);
    std::vector<T> values(count);
    std::memcpy(values.data(), view.buf, count * sizeof(T));
    PyBuffer_Release(&view);
    if (count % columns || (rows && count != rows * columns))
        raise(PyExc_ValueError, "%s must have %zu values per row%s", name, columns, rows ? " and the expected rows" : "");
    return values;
}

Vector vec3(PyObject *object, const char *name) {
    const auto v = Conv<std::array<float, 3>>::from(object, name);
    return {v[0], v[1], v[2]};
}

VMatrix matrix(PyObject *numpy, PyObject *object, const char *name) {
    const auto m = rows_of<float>(numpy, object, 4, name, 4);
    return VMatrix(m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
}

PyObject *strings(const std::vector<std::string> &values) {
    Ref list = Ref::check(PyList_New(Py_ssize_t(values.size())));
    for (size_t i = 0; i < values.size(); ++i)
        put(list.get(), Py_ssize_t(i), Conv<std::string>::to(values[i]));
    return list.release();
}

PyObject *material_dict(const HeadlessViewer::Material &m, PyObject *material) {
    Ref params = Ref::check(PyDict_New()), edits = Ref::check(PyDict_New());
    for (const auto &[key, value] : m.params) {
        Ref v = Ref::check(Conv<std::string>::to(value));
        if (PyDict_SetItemString(params.get(), key.c_str(), v.get()) < 0)
            throw_py();
    }
    for (const auto &[key, value] : m.edits) {
        Ref v = value ? Ref::check(Conv<std::string>::to(*value)) : Ref(Py_NewRef(Py_None));
        if (PyDict_SetItemString(edits.get(), key.c_str(), v.get()) < 0)
            throw_py();
    }
    Ref name = Ref::check(Conv<std::string>::to(m.name)), vmt = Ref::check(Conv<std::string>::to(m.vmt)),
        shader = Ref::check(Conv<std::string>::to(m.shader)), error = Ref::check(Conv<std::string>::to(m.error)),
        ignored = Ref::check(strings(m.ignored)), text = Ref::check(Conv<std::string>::to(m.vmtText));
    return Py_BuildValue("{s:O,s:O,s:O,s:O,s:O,s:O,s:O,s:O,s:O}", "name", name.get(), "vmt", vmt.get(), "shader", shader.get(),
                         "params", params.get(), "edits", edits.get(), "error", error.get(), "ignored", ignored.get(),
                         "vmt_text", text.get(), "material", material);
}

PyObject *frame_arrays(PyObject *numpy, const HeadlessViewer::Frame &frame) {
    const auto make = [&](const void *data, size_t bytes, const char *dtype, std::initializer_list<int> shape) {
        Ref dims = Ref::check(PyTuple_New(Py_ssize_t(shape.size())));
        Py_ssize_t i = 0;
        for (const int size : shape)
            put(dims.get(), i++, PyLong_FromLong(size));
        Ref array = Ref::check(PyObject_CallMethod(numpy, "empty", "Os", dims.get(), dtype));
        Py_buffer view{};
        if (PyObject_GetBuffer(array.get(), &view, PyBUF_WRITABLE) < 0)
            throw_py();
        std::memcpy(view.buf, data, bytes);
        PyBuffer_Release(&view);
        return array;
    };
    Ref rgba = make(frame.rgba.data(), frame.rgba.size(), "uint8", {frame.height, frame.width, 4});
    Ref depth = frame.depth.empty() ? Ref(Py_NewRef(Py_None))
                                    : make(frame.depth.data(), frame.depth.size() * sizeof(float), "float32",
                                           {frame.height, frame.width});
    return PyTuple_Pack(2, rgba.get(), depth.get());
}

// ---- OffscreenFrame

PyObject *Frame_ready(PyObject *object, PyObject *) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<FrameObject *>(object);
        return PyBool_FromLong(self->frame->has_value() ||
                               self->future->wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    });
}

PyObject *Frame_result(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = reinterpret_cast<FrameObject *>(object);
        Args a("result", args, kwargs, {"timeout"}, 0, 1);
        if (!self->frame->has_value()) {
            if (a.has(0)) {
                const double timeout = PyFloat_AsDouble(a[0]);
                if (timeout == -1 && PyErr_Occurred())
                    throw_py();
                bool ready;
                {
                    ReleaseGil unlocked;
                    ready = self->future->wait_for(std::chrono::duration<double>(std::max(timeout, 0.0))) ==
                            std::future_status::ready;
                }
                if (!ready)
                    raise(PyExc_TimeoutError, "the frame is not ready");
            }
            *self->frame = call([&] { return self->future->get(); });
        }
        return frame_arrays(self->numpy, **self->frame);
    });
}

void Frame_dealloc(PyObject *object) {
    auto *self = reinterpret_cast<FrameObject *>(object);
    delete self->future;
    delete self->frame;
    Py_XDECREF(self->numpy);
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

PyMethodDef frame_methods[] = {
    {"ready", PYSMDL_METHOD(Frame_ready), METH_NOARGS,
     "ready() -> bool\n--\n\nWhether the pixels have arrived (result() would not block)."},
    {"result", PYSMDL_METHOD(Frame_result), PYSMDL_KW,
     "result(timeout: float | None = None) -> tuple[NDArray, NDArray | None]\n--\n\n"
     "(rgba uint8 (height, width, 4) display-encoded, depth float32 (height, width) 0..1 or None), rows bottom first."
     " Blocks until ready, or raises TimeoutError after timeout seconds."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot frame_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(Frame_dealloc)},
    {Py_tp_methods, frame_methods},
    {Py_tp_doc, const_cast<char *>("A frame requested from OffscreenViewer.request_frame(), read back asynchronously.")},
    {0, nullptr},
};
PyType_Spec frame_spec = {"pylib.studiomdl.OffscreenFrame", sizeof(FrameObject), 0, Py_TPFLAGS_DEFAULT, frame_slots};

// ---- OffscreenViewer

PyObject *Viewer_new(PyTypeObject *type, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("OffscreenViewer", args, kwargs, {"width", "height", "shader_dir"}, 0, 3);
        const int width = a.get<int>(0, 512), height = a.get<int>(1, 512);
        const auto shaders = a.has(2) ? fs_path(a[2], "shader_dir") : std::string();
        Ref numpy = Ref::check(PyImport_ImportModule("numpy"));
        auto materials = std::make_unique<std::vector<std::pair<std::string, Ref>>>();
        Ref object = Ref::check(PyType_GenericAlloc(type, 0));
        auto *self = viewer_of(object.get());
        auto *viewer = call([&] { return new HeadlessViewer(width, height, shaders); });
        self->materialSlots = materials.release();
        self->viewer = viewer;
        self->numpy = numpy.release();
        return object.release();
    });
}

void Viewer_dealloc(PyObject *object) {
    auto *self = viewer_of(object);
    {
        ReleaseGil unlocked; // joins the render thread
        delete self->viewer;
    }
    Py_XDECREF(self->numpy);
    delete self->materialSlots;
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

PyObject *Viewer_renderer(PyObject *object, void *) {
    return guarded([&]() -> PyObject * { return Conv<std::string>::to(viewer_of(object)->viewer->rendererName()); });
}

PyObject *Viewer_load_mesh(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("load_mesh", args, kwargs,
               {"positions", "normals", "indices", "uvs", "tangents", "materials", "material_paths", "parts", "game_dir", "name"}, 3, 4);
        const auto positions = rows_of<float>(self->numpy, a[0], 3, "positions");
        const auto normals = rows_of<float>(self->numpy, a[1], 3, "normals");
        const auto indices = rows_of<uint32_t>(self->numpy, a[2], 3, "indices");
        const auto uvs = a.has(3) ? rows_of<float>(self->numpy, a[3], 2, "uvs") : std::vector<float>{};
        const auto tangents = a.has(4) ? rows_of<float>(self->numpy, a[4], 4, "tangents") : std::vector<float>{};
        HeadlessViewer::Mesh mesh{.positions = positions, .normals = normals, .indices = indices, .uvs = uvs, .tangents = tangents};
        std::vector<std::pair<std::string, Ref>> slots;
        if (a.has(5)) {
            Ref iterator = Ref::check(PyObject_GetIter(a[5]));
            while (Ref entry{PyIter_Next(iterator.get())}) {
                auto asset = preview_material(entry.get());
                std::string name;
                if (asset) {
                    Ref pyName = Ref::check(PyObject_GetAttrString(entry.get(), "name"));
                    name = Conv<std::string>::from(pyName.get(), "material name");
                    if (name.empty())
                        name = "material_" + std::to_string(slots.size());
                } else {
                    name = Conv<std::string>::from(entry.get(), "material");
                    entry = Ref();
                }
                mesh.materials.push_back(name);
                mesh.materialAssets.push_back(std::move(asset));
                slots.emplace_back(std::move(name), std::move(entry));
            }
            if (PyErr_Occurred())
                throw_py();
        }
        if (a.has(6))
            mesh.materialPaths = string_list(a[6], "material_paths");
        if (a.has(7)) {
            const auto parts = rows_of<uint32_t>(self->numpy, a[7], 3, "parts");
            for (size_t i = 0; i < parts.size(); i += 3)
                mesh.parts.push_back({parts[i], parts[i + 1], int(parts[i + 2])});
        }
        if (a.has(8))
            mesh.gameDirectory = fs_path(a[8], "game_dir");
        if (a.has(9))
            mesh.name = Conv<std::string>::from(a[9], "name");
        call<false>([&] { self->viewer->loadMesh(mesh); });
        *self->materialSlots = std::move(slots);
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_load_model(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("load_model", args, kwargs, {"path"}, 1, 1);
        const auto path = fs_path(a[0], "path", false);
        HeadlessViewer::ModelInfo info;
        try {
            info = call<false>([&] { return self->viewer->loadModel(path); });
        } catch (const std::runtime_error &e) {
            set_smdl_error(SMDL_ERROR_IO, e.what(), path);
            throw_py();
        }
        self->materialSlots->clear();
        for (const auto &name : info.materials)
            self->materialSlots->emplace_back(name, Ref());
        Ref controllers = Ref::check(PyList_New(Py_ssize_t(info.controllers.size())));
        for (size_t i = 0; i < info.controllers.size(); ++i) {
            const auto &c = info.controllers[i];
            Ref name = Ref::check(Conv<std::string>::to(c.name));
            put(controllers.get(), Py_ssize_t(i), Py_BuildValue("(Odd)", name.get(), double(c.min), double(c.max)));
        }
        Ref bones = Ref::check(strings(info.bones)), sequences = Ref::check(strings(info.sequences)),
            materials = Ref::check(strings(info.materials)), bodyparts = Ref::check(strings(info.bodyParts));
        return Py_BuildValue("{s:O,s:O,s:O,s:O,s:O,s:O}", "bones", bones.get(), "sequences", sequences.get(), "materials",
                             materials.get(), "bodyparts", bodyparts.get(), "controllers", controllers.get(), "skinned",
                             info.skinned ? Py_True : Py_False);
    });
}

PyObject *Viewer_resize(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("resize", args, kwargs, {"width", "height"}, 2, 2);
        const int width = a.get<int>(0), height = a.get<int>(1);
        call([&] { viewer_of(object)->viewer->resize(width, height); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_background(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_background", args, kwargs, {"color"}, 1, 1);
        const auto color = vec3(a[0], "color");
        call([&] { viewer_of(object)->viewer->setBackground(color); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_orbit_camera(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_orbit_camera", args, kwargs, {"yaw", "pitch", "zoom", "pan"}, 2, 4);
        const float yaw = a.get<float>(0), pitch = a.get<float>(1), zoom = a.get<float>(2, 1.f);
        const Vector pan = a.has(3) ? vec3(a[3], "pan") : Vector(0, 0, 0);
        call([&] { viewer_of(object)->viewer->setOrbitCamera(yaw, pitch, zoom, pan); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_view_projection(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("set_view_projection", args, kwargs, {"view", "projection"}, 2, 2);
        const auto view = matrix(self->numpy, a[0], "view"), projection = matrix(self->numpy, a[1], "projection");
        call([&] { self->viewer->setViewProjection(view, projection); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_light(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_light", args, kwargs, {"direction", "color", "ambient"}, 3, 3);
        const auto direction = vec3(a[0], "direction"), color = vec3(a[1], "color"), ambient = vec3(a[2], "ambient");
        call([&] { viewer_of(object)->viewer->setLight(direction, color, ambient); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_lights(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_lights", args, kwargs, {"lights", "ambient"}, 2, 2);
        const auto ambient = vec3(a[1], "ambient");
        Ref iter = Ref::check(PyObject_GetIter(a[0]));
        std::array<ViewerLight, MaxViewerLights> lights;
        size_t count = 0;
        while (Ref item{PyIter_Next(iter.get())}) {
            if (count == lights.size())
                raise(PyExc_ValueError, "expected zero to four lights");
            const auto fields = PySequence_Size(item.get());
            if (fields < 0)
                throw_py();
            if (fields != 4)
                raise(PyExc_ValueError, "a light is (kind, vector, color, quadratic)");
            const auto get = [&](int field) { return Ref::check(PySequence_GetItem(item.get(), field)); };
            const auto kind = Conv<std::string>::from(get(0).get(), "light kind");
            if (kind != "point" && kind != "directional")
                raise(PyExc_ValueError, "light kind must be 'point' or 'directional'");
            lights[count++] = {vec3(get(1).get(), "light position or direction"), vec3(get(2).get(), "light color"),
                               Conv<float>::from(get(3).get(), "quadratic"), kind == "directional"};
        }
        if (PyErr_Occurred())
            throw_py();
        call([&] { viewer_of(object)->viewer->setLights(std::span(lights).first(count), ambient); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_pose(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("set_pose", args, kwargs, {"bone_to_model", "jiggle"}, 0, 1);
        std::vector<matrix3x4_t> pose;
        if (a.has(0)) {
            const auto values = rows_of<float>(self->numpy, a[0], 12, "bone_to_model");
            pose.resize(values.size() / 12);
            static_assert(sizeof(matrix3x4_t) == 12 * sizeof(float));
            std::memcpy(static_cast<void *>(pose.data()), values.data(), values.size() * sizeof(float));
        }
        const bool jiggle = a.get<bool>(1, false);
        call([&] { self->viewer->setPose(pose, jiggle); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_flex(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("set_flex", args, kwargs, {"controllers"}, 1, 1);
        const auto values = rows_of<float>(self->numpy, a[0], 1, "controllers");
        call([&] { self->viewer->setFlexControllers(values); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_sequence(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_sequence", args, kwargs, {"index"}, 1, 1);
        const int index = a.get<int>(0);
        call([&] { viewer_of(object)->viewer->setSequence(index); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_advance(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("advance", args, kwargs, {"seconds"}, 1, 1);
        const float seconds = a.get<float>(0);
        call([&] { viewer_of(object)->viewer->advance(seconds); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_skin(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_skin", args, kwargs, {"skin"}, 1, 1);
        const int skin = a.get<int>(0);
        call([&] { viewer_of(object)->viewer->setSkin(skin); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_bodygroup(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_bodygroup", args, kwargs, {"bodypart", "model"}, 2, 2);
        const int part = a.get<int>(0), model = a.get<int>(1);
        call([&] { viewer_of(object)->viewer->setBodygroup(part, model); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_eye_look(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_eye_look", args, kwargs, {"enabled"}, 1, 1);
        const bool enabled = a.get<bool>(0);
        call([&] { viewer_of(object)->viewer->setEyeLook(enabled); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_ambient_occlusion(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_ambient_occlusion", args, kwargs, {"enabled", "radius", "strength", "bias"}, 1, 4);
        const bool enabled = a.get<bool>(0);
        const float radius = a.get<float>(1, 15.f), strength = a.get<float>(2, 1.f), bias = a.get<float>(3, 0.0005f);
        call([&] { viewer_of(object)->viewer->setAmbientOcclusion(enabled, radius, strength, bias); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_eyeball(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_eyeball", args, kwargs, {"eyeball", "bone", "position", "diameter", "z_angle", "pupil_scale"}, 4, 6);
        const auto eyeball = a.get<int>(0), bone = a.get<int>(1);
        const auto position = vec3(a[2], "position");
        const float diameter = a.get<float>(3), zAngle = a.get<float>(4, 0.f), pupilScale = a.get<float>(5, 1.f);
        if (eyeball < 0)
            raise(PyExc_IndexError, "eyeball index out of range");
        call([&] { viewer_of(object)->viewer->setEyeball(size_t(eyeball), bone, position, diameter, zAngle, pupilScale); });
        Py_RETURN_NONE;
    });
}

PyObject *Viewer_set_max_eye_deflection(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_max_eye_deflection", args, kwargs, {"cosine"}, 1, 1);
        const float cosine = a.get<float>(0);
        call([&] { viewer_of(object)->viewer->setMaxEyeDeflection(cosine); });
        Py_RETURN_NONE;
    });
}

constexpr std::pair<std::string_view, float JiggleParams::*> jiggle_fields[] = {
#define JIGGLE_FIELD(field) {#field, &JiggleParams::field}
    JIGGLE_FIELD(length), JIGGLE_FIELD(tipMass), JIGGLE_FIELD(yawStiffness), JIGGLE_FIELD(yawDamping),
    JIGGLE_FIELD(pitchStiffness), JIGGLE_FIELD(pitchDamping), JIGGLE_FIELD(alongStiffness), JIGGLE_FIELD(alongDamping),
    JIGGLE_FIELD(angleLimit), JIGGLE_FIELD(minYaw), JIGGLE_FIELD(maxYaw), JIGGLE_FIELD(yawFriction), JIGGLE_FIELD(yawBounce),
    JIGGLE_FIELD(minPitch), JIGGLE_FIELD(maxPitch), JIGGLE_FIELD(pitchFriction), JIGGLE_FIELD(pitchBounce),
    JIGGLE_FIELD(baseMass), JIGGLE_FIELD(baseStiffness), JIGGLE_FIELD(baseDamping), JIGGLE_FIELD(baseMinLeft),
    JIGGLE_FIELD(baseMaxLeft), JIGGLE_FIELD(baseLeftFriction), JIGGLE_FIELD(baseMinUp), JIGGLE_FIELD(baseMaxUp),
    JIGGLE_FIELD(baseUpFriction), JIGGLE_FIELD(baseMinForward), JIGGLE_FIELD(baseMaxForward), JIGGLE_FIELD(baseForwardFriction),
#undef JIGGLE_FIELD
};

PyObject *Viewer_jiggles(PyObject *object, PyObject *) {
    return guarded([&]() -> PyObject * {
        const auto rules = call([&] { return viewer_of(object)->viewer->jiggles(); });
        Ref out = Ref::check(PyDict_New());
        for (const auto &[bone, rule] : rules) {
            Ref key = Ref::check(PyLong_FromLong(bone));
            Ref params = Ref::check(Py_BuildValue("{s:I}", "flags", rule.flags));
            for (const auto &[name, field] : jiggle_fields) {
                Ref value = Ref::check(PyFloat_FromDouble(rule.*field));
                if (PyDict_SetItemString(params.get(), name.data(), value.get()) < 0)
                    throw_py();
            }
            if (PyDict_SetItem(out.get(), key.get(), params.get()) < 0)
                throw_py();
        }
        return out.release();
    });
}

PyObject *Viewer_set_jiggle(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("set_jiggle", args, kwargs, {"bone", "params"}, 2, 2);
        const int bone = a.get<int>(0);
        auto &viewer = *viewer_of(object)->viewer;
        if (a[1] == Py_None) {
            call([&] { viewer.setJiggle(bone, std::nullopt); });
            Py_RETURN_NONE;
        }
        if (!PyDict_Check(a[1]))
            raise(PyExc_TypeError, "params must be a dict of jiggle fields or None");
        const auto rules = viewer.jiggles();
        const auto it = rules.find(bone);
        if (it == rules.end())
            raise(PyExc_IndexError, "bone has no jiggle rule");
        auto rule = it->second;
        Py_ssize_t pos = 0;
        PyObject *key, *value;
        while (PyDict_Next(a[1], &pos, &key, &value)) {
            const auto name = Conv<std::string>::from(key, "jiggle field");
            if (name == "flags") {
                rule.flags = Conv<uint32_t>::from(value, "flags");
                continue;
            }
            const auto field = std::ranges::find_if(jiggle_fields, [&](const auto &entry) { return entry.first == name; });
            if (field == std::end(jiggle_fields))
                raise(PyExc_ValueError, "unknown jiggle field: %s", name.c_str());
            rule.*(field->second) = Conv<float>::from(value, field->first.data());
        }
        try {
            viewer.setJiggle(bone, rule);
        } catch (const std::invalid_argument &e) {
            raise(PyExc_ValueError, "%s", e.what());
        }
        Py_RETURN_NONE;
    });
}

int material_index(ViewerObject *viewer, PyObject *key) {
    const auto &slots = *viewer->materialSlots;
    if (PyUnicode_Check(key)) {
        const auto name = Conv<std::string>::from(key, "material slot");
        const auto it = std::ranges::find(slots, name, &std::pair<std::string, Ref>::first);
        if (it == slots.end())
            raise(PyExc_KeyError, "%s", name.c_str());
        return int(it - slots.begin());
    }
    const int index = Conv<int>::from(key, "material slot");
    if (index < 0 || size_t(index) >= slots.size())
        raise(PyExc_IndexError, "material slot out of range");
    return index;
}

Ref original_material(ViewerObject *self, int index) {
    const auto [path, text] = call<false>([&] { return self->viewer->materialSource(index); });
    const auto &name = (*self->materialSlots)[index].first;
    try {
        return Ref::check(preview_material_from_vmt(text, name, path));
    } catch (const PyError &) {
        if (!PyErr_ExceptionMatches(PyExc_ValueError))
            throw;
        PyErr_Clear(); // malformed original still has a slot and the renderer's error report
        return Ref::check(preview_material_from_vmt({}, name, path));
    }
}

PyObject *bound_material(ViewerObject *self, int index) {
    auto &entry = (*self->materialSlots)[index].second;
    if (!entry) {
        auto material = original_material(self, index);
        call<false>([&] { self->viewer->setMaterial(index, preview_material(material.get()), false); });
        entry = std::move(material);
    }
    return entry.get();
}

PyObject *Viewer_materials(PyObject *object, PyObject *) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        const auto materials = call<false>([&] { return self->viewer->materials(); });
        Ref list = Ref::check(PyList_New(Py_ssize_t(materials.size())));
        for (size_t i = 0; i < materials.size(); ++i)
            put(list.get(), Py_ssize_t(i), material_dict(materials[i], bound_material(self, int(i))));
        return list.release();
    });
}

PyObject *Viewer_material(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("material", args, kwargs, {"slot"}, 1, 1);
        return Py_NewRef(bound_material(self, material_index(self, a[0])));
    });
}

PyObject *Viewer_set_material(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("set_material", args, kwargs, {"slot", "material"}, 2, 2);
        const int index = material_index(self, a[0]);
        auto material = a[1] == Py_None ? original_material(self, index) : Ref(Py_NewRef(a[1]));
        auto asset = preview_material(material.get());
        if (!asset)
            raise(PyExc_TypeError, "material must be a Material or None");
        const auto report = call<false>([&] { return self->viewer->setMaterial(index, std::move(asset)); });
        (*self->materialSlots)[index].second = std::move(material);
        return material_dict(report, (*self->materialSlots)[index].second.get());
    });
}

PyObject *Viewer_request_frame(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("request_frame", args, kwargs, {"depth"}, 0, 1);
        const bool depth = a.get<bool>(0, false);
        Ref frame = Ref::check(PyType_GenericAlloc(FrameType, 0));
        auto *out = reinterpret_cast<FrameObject *>(frame.get());
        out->frame = new std::optional<HeadlessViewer::Frame>();
        out->future = new std::future<HeadlessViewer::Frame>(self->viewer->requestFrame(depth));
        out->numpy = Py_NewRef(self->numpy);
        return frame.release();
    });
}

PyObject *Viewer_render(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = viewer_of(object);
        Args a("render", args, kwargs, {"depth"}, 0, 1);
        const bool depth = a.get<bool>(0, false);
        const auto frame = call([&] { return self->viewer->requestFrame(depth).get(); });
        return frame_arrays(self->numpy, frame);
    });
}

PyGetSetDef viewer_attributes[] = {
    {"renderer", Viewer_renderer, nullptr, const_cast<char *>("str\n--\n\nThe OpenGL renderer string."), nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

#define VIEWER_METHOD(name, flags, doc) {#name, PYSMDL_METHOD(Viewer_##name), flags, doc}
PyMethodDef viewer_methods[] = {
    VIEWER_METHOD(load_mesh, PYSMDL_KW,
                  "load_mesh(positions: NDArray, normals: NDArray, indices: NDArray, uvs: NDArray | None = None, *,"
                  " tangents: NDArray | None = None, materials: _abc.Sequence[str | Material] | None = None,"
                  " material_paths: StrSequence | None = None, parts: NDArray | None = None,"
                  " game_dir: StrPath | None = None, name: str = 'mesh') -> None\n--\n\n"
                  "Show a mesh as if loaded from models/<name>.mdl in game_dir: (N, 3) positions and normals, (M, 3)"
                  " triangle indices, optional (N, 2) uvs and (N, 4) tangents (derived from uvs when omitted). parts:"
                  " (first_triangle, triangle_count, material) rows; strings resolve like MDL textures under"
                  " material_paths ($cdmaterials), while Material objects bind directly. Without materials it draws lit gray."),
    VIEWER_METHOD(load_model, PYSMDL_KW,
                  "load_model(path: StrPath) -> dict[str, object]\n--\n\n"
                  "Show a compiled MDL (needs shader_dir). Returns bones, sequences, materials, bodyparts, controllers"
                  " [(name, min, max)] and skinned."),
    VIEWER_METHOD(resize, PYSMDL_KW, "resize(width: int, height: int) -> None\n--\n\nFrame size in pixels."),
    VIEWER_METHOD(set_background, PYSMDL_KW, "set_background(color: Vec3) -> None\n--\n\nDisplay RGB 0..1."),
    VIEWER_METHOD(set_orbit_camera, PYSMDL_KW,
                  "set_orbit_camera(yaw: float, pitch: float, zoom: float = 1.0, pan: Vec3 | None = None) -> None\n--\n\n"
                  "HLMV's orbit camera around the model (radians, pan in model units); replaces set_view_projection."),
    VIEWER_METHOD(set_view_projection, PYSMDL_KW,
                  "set_view_projection(view: NDArray, projection: NDArray) -> None\n--\n\n"
                  "Row-major 4x4 OpenGL view (model to eye) and projection matrices in model units, e.g. Blender's"
                  " view_matrix @ model and window_matrix."),
    VIEWER_METHOD(set_light, PYSMDL_KW,
                  "set_light(direction: Vec3, color: Vec3, ambient: Vec3) -> None\n--\n\n"
                  "One directional light (direction of travel, model space) and uniform ambient, linear RGB."),
    VIEWER_METHOD(set_lights, PYSMDL_KW,
                  "set_lights(lights: Iterable[tuple[str, Vec3, Vec3, float]], ambient: Vec3) -> None\n--\n\n"
                  "Replace zero to four unshadowed lights plus ambient. Each light is (kind, vector, RGB, quadratic):"
                  " 'point' uses a model-space position and 1/(1+quadratic*d*d) falloff; 'directional' uses the"
                  " direction of travel and ignores falloff. RGB and ambient are linear."),
    VIEWER_METHOD(set_pose, PYSMDL_KW,
                  "set_pose(bone_to_model: NDArray | None = None, *, jiggle: bool = False) -> None\n--\n\n"
                  "Bone-to-model matrices (bones, 3, 4); None plays the sequence. Jiggle runs in model space on"
                  " top of the supplied pose and steps with advance()."),
    VIEWER_METHOD(set_flex, PYSMDL_KW,
                  "set_flex(controllers: NDArray) -> None\n--\n\nOne value per flex controller, in controller units."),
    VIEWER_METHOD(set_sequence, PYSMDL_KW, "set_sequence(index: int) -> None\n--\n\nPlay a sequence."),
    VIEWER_METHOD(advance, PYSMDL_KW,
                  "advance(seconds: float) -> None\n--\n\nAdvance the animation clock (sequence, jiggle bones)."),
    VIEWER_METHOD(set_skin, PYSMDL_KW, "set_skin(skin: int) -> None\n--\n\nSkin family."),
    VIEWER_METHOD(set_bodygroup, PYSMDL_KW,
                  "set_bodygroup(bodypart: int, model: int) -> None\n--\n\nSubmodel shown for a body part."),
    VIEWER_METHOD(set_eye_look, PYSMDL_KW, "set_eye_look(enabled: bool) -> None\n--\n\nEyes aim at the camera."),
    VIEWER_METHOD(set_ambient_occlusion, PYSMDL_KW,
                  "set_ambient_occlusion(enabled: bool, radius: float = 15.0, strength: float = 1.0, bias: float = 0.0005) -> None\n--\n\n"
                  "SFM's screen-space ambient occlusion (DmeCamera SSAORadius, SSAOStrength, SSAOBias)."),
    VIEWER_METHOD(set_eyeball, PYSMDL_KW,
                  "set_eyeball(eyeball: int, bone: int, position: Vec3, diameter: float, z_angle: float = 0.0,"
                  " pupil_scale: float = 1.0) -> None\n--\n\n"
                  "Replace an eyeball (model order) of the loaded MDL in memory as studiomdl's `eyeball` compiles it:"
                  " compiled bone index, model-space center, diameter, iris angle in degrees and pupil scale."),
    VIEWER_METHOD(set_max_eye_deflection, PYSMDL_KW,
                  "set_max_eye_deflection(cosine: float) -> None\n--\n\n"
                  "Set the loaded MDL's max eye deflection cosine in memory (0: the engine's 30 degrees)."),
    VIEWER_METHOD(jiggles, METH_NOARGS,
                  "jiggles() -> dict[int, dict[str, int | float]]\n--\n\n"
                  "Current jiggle rules by bone index, with angles in radians and flags as a bitmask."),
    VIEWER_METHOD(set_jiggle, PYSMDL_KW,
                  "set_jiggle(bone: int, params: dict[str, int | float] | None) -> None\n--\n\n"
                  "Update the supplied fields of an existing rule in memory; None restores its load-time values."),
    VIEWER_METHOD(materials, METH_NOARGS,
                  "materials() -> list[dict[str, object]]\n--\n\n"
                  "Every model material: slot metadata, last build error, ignored parameters and bound Material."),
    VIEWER_METHOD(material, PYSMDL_KW,
                  "material(slot: int | str) -> Material\n--\n\nReturn the live Material bound to this slot."),
    VIEWER_METHOD(set_material, PYSMDL_KW,
                  "set_material(slot: int | str, material: Material | None) -> dict[str, object]\n--\n\n"
                  "Bind a live Material, or pass None to restore the original VMT. Returns the build report."),
    VIEWER_METHOD(request_frame, PYSMDL_KW,
                  "request_frame(depth: bool = False) -> OffscreenFrame\n--\n\n"
                  "Render with the current state and start an asynchronous readback."),
    VIEWER_METHOD(render, PYSMDL_KW,
                  "render(depth: bool = False) -> tuple[NDArray, NDArray | None]\n--\n\n"
                  "Render and wait for the pixels: request_frame(depth).result()."),
    {nullptr, nullptr, 0, nullptr},
};
#undef VIEWER_METHOD

PyType_Slot viewer_slots[] = {
    {Py_tp_new, reinterpret_cast<void *>(Viewer_new)},
    {Py_tp_dealloc, reinterpret_cast<void *>(Viewer_dealloc)},
    {Py_tp_getset, viewer_attributes},
    {Py_tp_methods, viewer_methods},
    {Py_tp_doc, const_cast<char *>("OffscreenViewer(width: int = 512, height: int = 512, shader_dir: StrPath | None = None)\n--\n\n"
                                   "HLMV rendering offscreen on its own OpenGL context and thread; shader_dir is an SFM"
                                   " install, game or platform/shaders/fxc directory (needed for MDLs).")},
    {0, nullptr},
};
PyType_Spec viewer_spec = {"pylib.studiomdl.OffscreenViewer", sizeof(ViewerObject), 0, Py_TPFLAGS_DEFAULT, viewer_slots};
}

int init_offscreen_viewer(PyObject *module) {
    return guarded([&] {
        add_typing("OffscreenViewer.__new__",
                   "(width: int = 512, height: int = 512, shader_dir: StrPath | None = None) -> OffscreenViewer");
        if (typed_members("OffscreenViewer", viewer_methods, viewer_attributes) < 0 ||
            typed_members("OffscreenFrame", frame_methods, nullptr) < 0)
            return -1;
        Ref frame = Ref::check(PyType_FromSpec(&frame_spec));
        FrameType = reinterpret_cast<PyTypeObject *>(frame.get());
        if (PyModule_AddObjectRef(module, "OffscreenFrame", frame.get()) < 0)
            return -1;
        frame.release(); // FrameType stays alive for the module's lifetime
        Ref viewer = Ref::check(PyType_FromSpec(&viewer_spec));
        return PyModule_AddObjectRef(module, "OffscreenViewer", viewer.get());
    });
}
}
