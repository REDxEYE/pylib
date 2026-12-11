// pylib.studiomdl.JiggleSimulation: Source's $jigglebone simulation on any skeleton (studiomdl_v2 JiggleSimulation).
#include "jiggle_fields.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace pysmdl {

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

PyObject *jiggle_dict(const JiggleParams &rule) {
    Ref params = Ref::check(Py_BuildValue("{s:I}", "flags", rule.flags));
    for (const auto &[name, field] : jiggle_fields) {
        Ref value = Ref::check(PyFloat_FromDouble(rule.*field));
        if (PyDict_SetItemString(params.get(), name.data(), value.get()) < 0)
            throw_py();
    }
    return params.release();
}

void update_jiggle(JiggleParams &rule, PyObject *dict) {
    if (!PyDict_Check(dict))
        raise(PyExc_TypeError, "params must be a dict of jiggle fields or None");
    Py_ssize_t pos = 0;
    PyObject *key, *value;
    while (PyDict_Next(dict, &pos, &key, &value)) {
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
}

namespace {

struct SimulationObject {
    PyObject_HEAD
    JiggleSimulation *simulation;
    std::vector<int> *parents;
    std::vector<std::optional<JiggleParams>> *rules;
    PyObject *numpy;
};

SimulationObject *simulation_of(PyObject *object) { return reinterpret_cast<SimulationObject *>(object); }

PyObject *Simulation_new(PyTypeObject *type, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        Args a("JiggleSimulation", args, kwargs, {"parents"}, 1, 1);
        const Py_ssize_t size = PySequence_Size(a[0]);
        if (size < 0)
            throw_py();
        std::vector<int> parents(static_cast<size_t>(size));
        for (size_t i = 0; i < parents.size(); ++i)
            parents[i] = Conv<int>::from(Ref::check(PySequence_GetItem(a[0], Py_ssize_t(i))).get(), "parents");
        for (size_t i = 0; i < parents.size(); ++i)
            if (parents[i] < -1 || parents[i] >= int(i))
                raise(PyExc_ValueError, "parents[%zu] must be -1 or a lower bone index", i);
        Ref numpy = Ref::check(PyImport_ImportModule("numpy"));
        Ref object = Ref::check(PyType_GenericAlloc(type, 0));
        auto *self = simulation_of(object.get());
        self->simulation = new JiggleSimulation();
        self->rules = new std::vector<std::optional<JiggleParams>>(parents.size());
        self->parents = new std::vector<int>(std::move(parents));
        self->numpy = numpy.release();
        return object.release();
    });
}

void Simulation_dealloc(PyObject *object) {
    auto *self = simulation_of(object);
    delete self->simulation;
    delete self->parents;
    delete self->rules;
    Py_XDECREF(self->numpy);
    auto *type = Py_TYPE(object);
    reinterpret_cast<freefunc>(PyType_GetSlot(type, Py_tp_free))(object);
    Py_DECREF(type);
}

int bone_index(SimulationObject *self, PyObject *object) {
    const int bone = Conv<int>::from(object, "bone");
    if (bone < 0 || size_t(bone) >= self->parents->size())
        raise(PyExc_IndexError, "bone out of range");
    return bone;
}

PyObject *Simulation_set_rule(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = simulation_of(object);
        Args a("set_rule", args, kwargs, {"bone", "params"}, 2, 2);
        const int bone = bone_index(self, a[0]);
        auto &slot = (*self->rules)[bone];
        if (a[1] == Py_None) {
            slot.reset();
            self->simulation->Reset(bone);
            Py_RETURN_NONE;
        }
        JiggleParams rule;
        update_jiggle(rule, a[1]);
        try {
            ValidateJiggleParams(rule);
        } catch (const std::invalid_argument &e) {
            raise(PyExc_ValueError, "%s", e.what());
        }
        if (!slot)
            self->simulation->Reset(bone);
        slot = rule;
        Py_RETURN_NONE;
    });
}

PyObject *Simulation_reset(PyObject *object, PyObject *) {
    return guarded([&]() -> PyObject * {
        simulation_of(object)->simulation->Reset();
        Py_RETURN_NONE;
    });
}

PyObject *Simulation_solve(PyObject *object, PyObject *args, PyObject *kwargs) {
    return guarded([&]() -> PyObject * {
        auto *self = simulation_of(object);
        Args a("solve", args, kwargs, {"bone_to_model", "time"}, 2, 2);
        const size_t count = self->parents->size();
        Ref input = Ref::check(PyObject_CallMethod(self->numpy, "ascontiguousarray", "Os", a[0], "float32"));
        Py_buffer view{};
        if (PyObject_GetBuffer(input.get(), &view, PyBUF_ND) < 0)
            throw_py();
        struct Release {
            Py_buffer *view;
            ~Release() { PyBuffer_Release(view); }
        } release{&view};
        if (view.ndim != 3 || view.shape[0] != Py_ssize_t(count) || view.shape[1] != 3 || view.shape[2] != 4)
            raise(PyExc_ValueError, "bone_to_model must have shape (%zu, 3, 4)", count);
        const float time = Conv<float>::from(a[1], "time");
        static_assert(sizeof(matrix3x4_t) == 12 * sizeof(float));
        std::vector<matrix3x4_t> pose(count), result(count);
        if (count)
            std::memcpy(static_cast<void *>(pose.data()), view.buf, count * sizeof(matrix3x4_t));
        std::vector<const JiggleParams *> rules(count);
        for (size_t i = 0; i < count; ++i)
            rules[i] = (*self->rules)[i] ? &*(*self->rules)[i] : nullptr;
        self->simulation->SolvePose(*self->parents, rules, time, pose, result);
        Ref shape = Ref::check(Py_BuildValue("(nii)", Py_ssize_t(count), 3, 4));
        Ref output = Ref::check(PyObject_CallMethod(self->numpy, "empty", "Os", shape.get(), "float32"));
        Py_buffer out{};
        if (PyObject_GetBuffer(output.get(), &out, PyBUF_WRITABLE) < 0)
            throw_py();
        if (count)
            std::memcpy(out.buf, result.data(), count * sizeof(matrix3x4_t));
        PyBuffer_Release(&out);
        return output.release();
    });
}

PyMethodDef simulation_methods[] = {
    {"set_rule", PYSMDL_METHOD(Simulation_set_rule), PYSMDL_KW,
     "set_rule(bone: int, params: dict[str, float] | None) -> None\n--\n\n"
     "Jiggle `bone` by the rule `params` (\"flags\" and OffscreenViewer.jiggles()' camelCase fields, angles in radians; "
     "unnamed fields keep HLMV's defaults), or stop jiggling it with None."},
    {"reset", PYSMDL_METHOD(Simulation_reset), METH_NOARGS,
     "reset() -> None\n--\n\nForget all motion: bones start again from their next pose."},
    {"solve", PYSMDL_METHOD(Simulation_solve), PYSMDL_KW,
     "solve(bone_to_model: ArrayLike, time: float) -> numpy.ndarray\n--\n\n"
     "Jiggle a (bones, 3, 4) bone-to-model pose, stepping the simulation to `time` (seconds; the same time again "
     "repeats the last step). Bones under a jiggled one move with it. Returns the jiggled pose as float32. Positions "
     "are in the rules' units: Source units for MDL rules."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot simulation_slots[] = {
    {Py_tp_new, reinterpret_cast<void *>(Simulation_new)},
    {Py_tp_dealloc, reinterpret_cast<void *>(Simulation_dealloc)},
    {Py_tp_methods, simulation_methods},
    {Py_tp_doc, const_cast<char *>(
        "JiggleSimulation(parents: Sequence[int])\n--\n\n"
        "Source's $jigglebone simulation on a skeleton: `parents[i]` is bone i's parent, -1 or a lower index.")},
    {0, nullptr},
};

PyType_Spec simulation_spec = {"pylib.studiomdl.JiggleSimulation", sizeof(SimulationObject), 0, Py_TPFLAGS_DEFAULT,
                               simulation_slots};

}

int init_jiggle_simulation(PyObject *module) {
    return guarded([&] {
        add_typing("JiggleSimulation.__new__", "(parents: Sequence[int]) -> JiggleSimulation");
        if (typed_members("JiggleSimulation", simulation_methods, nullptr) < 0)
            return -1;
        Ref type = Ref::check(PyType_FromSpec(&simulation_spec));
        return PyModule_AddObjectRef(module, "JiggleSimulation", type.get());
    });
}

}
