#pragma once

#include "modules/studiomdl/bind.h"
#include "jiggle_simulation.h"

namespace pysmdl {

// A jiggle rule as a dict: "flags" and JiggleParams' camelCase fields (angles in radians).
PyObject *jiggle_dict(const JiggleParams &rule);
// Overwrites the fields `dict` names; TypeError for a non-dict, ValueError for an unknown field.
void update_jiggle(JiggleParams &rule, PyObject *dict);

}
