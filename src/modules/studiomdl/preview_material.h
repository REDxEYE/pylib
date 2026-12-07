//
// pylib.studiomdl.Material: a VMT as an editable parameter table behind a shared native snapshot.
//
// Every change republishes an immutable hlmv::MaterialContent (VMT text plus token -> TextureAsset map) into the
// material's MaterialAsset, which renderers read without touching Python. Texture objects are referenced by their
// public name when it is unique in the material, else by a reserved placeholder "__pylib_texture_<n>"; both are keys
// of MaterialContent::textures.
//
#ifndef PYLIB_STUDIOMDL_PREVIEW_MATERIAL_H
#define PYLIB_STUDIOMDL_PREVIEW_MATERIAL_H

#include <Python.h>

#include <map>
#include <memory>
#include <string_view>

#include "material_asset.h"

namespace pysmdl {

// Registers Material (after Texture) in the module; -1 with an exception set on failure.
int init_preview_material(PyObject *module);

// The native asset behind a Material; empty when `object` is not one. Its content is null until a material built
// from empty VMT text (a model slot whose VMT is missing) is edited for the first time.
std::shared_ptr<hlmv::MaterialAsset> preview_material(PyObject *object);

#ifdef PYLIB_WITH_PREVIEW_SHADER
// Effective scalar parameters, with embedded Texture objects represented by tokens in texture_objects.
std::string preview_shader_parameters(PyObject *object, std::map<std::string, std::string, std::less<>> &params,
                                      PyObject *texture_objects);
#endif

// New Material parsed from VMT text (new reference; throws PyError). Empty text gives an editable empty Material whose
// native content stays null until its first edit. `path`: the origin file, empty for none.
PyObject *preview_material_from_vmt(std::string_view text, std::string_view name, std::string_view path);

} // namespace pysmdl

#endif // PYLIB_STUDIOMDL_PREVIEW_MATERIAL_H
