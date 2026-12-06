//
// pylib.studiomdl.Texture: a texture source shared with OffscreenViewer through an hlmv::TextureAsset snapshot.
//

#ifndef PYLIB_STUDIOMDL_PREVIEW_TEXTURE_H
#define PYLIB_STUDIOMDL_PREVIEW_TEXTURE_H

#include <Python.h>

#include <memory>
#include <string>
#include <string_view>

#include "material_asset.h"

namespace pysmdl {

// Registers Texture in the module (-1 with an exception set on failure).
int init_preview_texture(PyObject *module);

// The shared asset of a Texture; empty (no error set) when `object` is not a Texture.
std::shared_ptr<hlmv::TextureAsset> preview_texture(PyObject *object);

// Texture.name, empty when unnamed or when `object` is not a Texture.
std::string preview_texture_name(PyObject *object);

// New Texture of kind 'game' (resolved by the viewer that binds it); throws PyError.
PyObject *preview_game_texture(std::string_view name);

// Writes the texture as a VTF atomically (temp file + rename); new reference to None. Throws PyError.
PyObject *preview_texture_save(PyObject *object, std::string_view path);

} // namespace pysmdl

#endif //PYLIB_STUDIOMDL_PREVIEW_TEXTURE_H
