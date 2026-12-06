"""pylib.studiomdl.Material: the VMT parameter table, in-place VMT patching and saving."""
import os
import tempfile
import unittest
from pathlib import Path

from test_studiomdl import smdl

HAS_MATERIAL = smdl is not None and hasattr(smdl, 'Material')

COMMENTED = '''// leading
"VertexLitGeneric"
{
	// base
	"$basetexture" "models/x/body" // trailing

	"Proxies"
	{
		// pulse
		"Sine"
		{
			"sineperiod" "2"
		}
	}
	"$nocull" 1
}
'''


def pixels(value=255):
    import numpy as np
    return np.full((2, 2, 4), value, np.uint8)


@unittest.skipUnless(HAS_MATERIAL, 'material bindings not built')
class MaterialTableTests(unittest.TestCase):
    def test_constructor_formats_values_in_vmt_form(self):
        material = smdl.Material('VertexLitGeneric', {
            '$basetexture': 'a/b', '$alpha': 0.25, '$color2': (1, 0, 0.5), '$nocull': 1, '$phong': True,
            '$gain': 3.0,
        }, name='x')
        self.assertEqual(material.to_vmt(),
                         '"VertexLitGeneric"\n{\n'
                         '\t"$basetexture" "a/b"\n\t"$alpha" "0.25"\n\t"$color2" "[1 0 0.5]"\n'
                         '\t"$nocull" "1"\n\t"$phong" "1"\n\t"$gain" "3"\n}\n')
        self.assertEqual((material.shader, material.name, material.path), ('VertexLitGeneric', 'x', None))

    def test_numpy_values(self):
        import numpy as np
        material = smdl.Material(params={'$color': np.array([1, 0, 0.5]), '$a': np.float32(0.25), '$i': np.int64(3)})
        self.assertEqual(dict(material.items()), {'$color': '[1 0 0.5]', '$a': '0.25', '$i': '3'})

    def test_keys_are_case_insensitive_and_none_deletes(self):
        material = smdl.Material(params={'$BaseTexture': 'a'})
        self.assertEqual(material['$basetexture'], 'a')
        self.assertIn('$BASETEXTURE', material)
        material['$basetexture'] = 'b'
        self.assertEqual(material.items(), [('$BaseTexture', 'b')])  # keeps its spelling
        material['$basetexture'] = None
        self.assertNotIn('$basetexture', material)
        material['$missing'] = None  # nothing to delete
        with self.assertRaises(KeyError):
            material['$basetexture']
        with self.assertRaises(KeyError):
            del material['$basetexture']

    def test_nested_blocks_are_dicts_and_round_trip(self):
        material = smdl.Material(params={'Proxies': {'Sine': {'resultVar': '$alpha', 'sineperiod': 2}}})
        text = material.to_vmt()
        self.assertEqual(text, '"VertexLitGeneric"\n{\n\t"Proxies"\n\t{\n\t\t"Sine"\n\t\t{\n'
                               '\t\t\t"resultVar" "$alpha"\n\t\t\t"sineperiod" "2"\n\t\t}\n\t}\n}\n')
        self.assertEqual(material['proxies'], {'Sine': {'resultVar': '$alpha', 'sineperiod': '2'}})
        self.assertEqual(smdl.Material.from_vmt(text).items(), material.items())

    def test_revision_bumps_once_per_change(self):
        material = smdl.Material(params={'$a': 1})
        first = material.revision
        material.update({'$a': 2, '$b': 3, '$c': None})
        self.assertEqual(material.revision, first + 1)
        material['$d'] = 1
        del material['$d']
        self.assertEqual(material.revision, first + 3)
        material['$never'] = None  # no change
        material.update({})
        self.assertEqual(material.revision, first + 3)

    def test_update_is_all_or_nothing(self):
        material = smdl.Material(params={'$a': 1})
        revision = material.revision
        with self.assertRaises(ValueError):
            material.update({'$a': 2, 'bad key': 3})
        with self.assertRaises(TypeError):
            material.update({'$a': 2, '$b': object()})
        self.assertEqual((material['$a'], material.revision), ('1', revision))

    def test_invalid_input_is_rejected(self):
        material = smdl.Material()
        for key in ('', 'a b', 'a"b', 'a{', 'a\0b'):
            with self.subTest(key=key), self.assertRaises(ValueError):
                material[key] = 1
        for value in ('a"b', 'a\nb', 'a\0b', float('nan'), float('inf'), ()):
            with self.subTest(value=value), self.assertRaises(ValueError):
                material['$x'] = value
        with self.assertRaises(TypeError):
            material['$x'] = object()
        with self.assertRaises(TypeError):
            material[1] = 'a'
        with self.assertRaises(ValueError):
            material.shader = 'two words'
        with self.assertRaises(ValueError):
            smdl.Material('')
        for text in ('"A" { "$x"', '"A" { "$x" }', 'A', '"A" { "$x" "y\0" }', '"A" { "unterminated }'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                smdl.Material.from_vmt(text)
        self.assertEqual(material.items(), [])

    def test_blank_vmt_is_an_editable_empty_material(self):
        material = smdl.Material.from_vmt('  \n', name='slot', path='/tmp/slot.vmt')
        self.assertEqual((material.shader, material.items(), material.name, material.path),
                         ('VertexLitGeneric', [], 'slot', '/tmp/slot.vmt'))
        material['$basetexture'] = 'a'
        self.assertEqual(material.to_vmt(), '"VertexLitGeneric"\n{\n\t"$basetexture" "a"\n}\n')

    def test_copy_is_independent(self):
        material = smdl.Material(params={'$a': 1, 'Proxies': {'X': {'y': 1}}})
        copy = material.copy()
        copy['$a'] = 2
        copy['Proxies'] = None
        self.assertEqual((material['$a'], 'Proxies' in material), ('1', True))
        self.assertEqual((copy['$a'], 'Proxies' in copy), ('2', False))


@unittest.skipUnless(HAS_MATERIAL, 'material bindings not built')
class MaterialVmtTests(unittest.TestCase):
    def test_unedited_file_text_is_returned_unchanged(self):
        self.assertEqual(smdl.Material.from_vmt(COMMENTED).to_vmt(), COMMENTED)

    def test_parameter_edits_keep_comments_and_layout(self):
        material = smdl.Material.from_vmt(COMMENTED)
        material['$basetexture'] = 'models/x/other'
        material['$alpha'] = 0.5
        del material['$nocull']
        expected = COMMENTED.replace('models/x/body', 'models/x/other').replace('\t"$nocull" 1\n', '')
        self.assertEqual(material.to_vmt(), expected[:-2] + '\t"$alpha" "0.5"\n}\n')

    def test_nested_edit_rewrites_only_the_changed_lines(self):
        material = smdl.Material.from_vmt(COMMENTED)
        proxies = material['Proxies']
        proxies['Sine']['sineperiod'] = 4
        material['Proxies'] = proxies
        self.assertEqual(material.to_vmt(), COMMENTED.replace('"sineperiod" "2"', '"sineperiod" "4"'))

    def test_nested_block_added_and_removed_in_place(self):
        material = smdl.Material.from_vmt(COMMENTED)
        del material['Proxies']
        out = material.to_vmt()
        for kept in ('// leading', '// base', '// trailing', '"$nocull" 1', '"$basetexture" "models/x/body"'):
            self.assertIn(kept, out)
        self.assertNotIn('Proxies', out)
        self.assertEqual(smdl.Material.from_vmt(out).items(), material.items())
        material['Proxies'] = {'Sine': {'sineperiod': 3}}
        self.assertEqual(smdl.Material.from_vmt(material.to_vmt())['Proxies'], {'Sine': {'sineperiod': '3'}})
        self.assertIn('// trailing', material.to_vmt())

    def test_shader_rename_keeps_the_rest(self):
        material = smdl.Material.from_vmt(COMMENTED)
        material.shader = 'UnlitGeneric'
        self.assertEqual(material.to_vmt(), COMMENTED.replace('"VertexLitGeneric"', '"UnlitGeneric"'))

    def test_crlf_layout_is_kept(self):
        text = COMMENTED.replace('\n', '\r\n')
        material = smdl.Material.from_vmt(text)
        proxies = material['Proxies']
        proxies['Sine']['phase'] = 1
        material['Proxies'] = proxies
        out = material.to_vmt()
        self.assertNotIn('\n', out.replace('\r\n', ''))
        self.assertIn('// pulse', out)
        self.assertIn('\t\t\t"sineperiod" "2"\r\n\t\t\t"phase" "1"\r\n', out)

    def test_patch_edits_go_to_insert_and_replace(self):
        text = ('patch\n{\n\tinclude "materials/base.vmt"\n\treplace\n\t{\n\t\t$basetexture "old"\n\t}\n}\n')
        material = smdl.Material.from_vmt(text)
        self.assertEqual(material['$basetexture'], 'old')
        material['$basetexture'] = 'new'
        material['$color2'] = [1, 0, 0]
        out = smdl.Material.from_vmt(material.to_vmt())
        self.assertEqual(out['replace'], {'$basetexture': 'new'})
        self.assertEqual(out['insert'], {'$color2': '[1 0 0]'})
        self.assertEqual(out['include'], 'materials/base.vmt')
        self.assertIn('include "materials/base.vmt"', material.to_vmt())

    def test_active_fallback_block_wins_like_the_material_system(self):
        text = '"VertexLitGeneric"\n{\n\t"$phong" "1"\n\t">=DX90"\n\t{\n\t\t"$phong" "0"\n\t}\n}\n'
        material = smdl.Material.from_vmt(text)
        self.assertEqual(material['$phong'], '0')
        material['$phong'] = 1
        out = smdl.Material.from_vmt(material.to_vmt())
        self.assertEqual(out['>=DX90'], {'$phong': '1'})
        self.assertEqual(out['$phong'], '1')


@unittest.skipUnless(HAS_MATERIAL and hasattr(smdl, 'Texture'), 'texture bindings not built')
class MaterialTextureTests(unittest.TestCase):
    def test_texture_params_are_written_by_name(self):
        game = smdl.Texture.from_game('models/x/body')
        named = smdl.Texture.from_pixels(pixels(), name='models/x/detail')
        material = smdl.Material(params={'$basetexture': game, '$detail': named, '$bumpmap': 'models/x/n'})
        self.assertEqual(dict(material.items()), {'$basetexture': game, '$detail': named, '$bumpmap': 'models/x/n'})
        self.assertIs(material['$basetexture'], game)
        self.assertEqual(material.to_vmt(), '"VertexLitGeneric"\n{\n\t"$basetexture" "models/x/body"\n'
                                            '\t"$detail" "models/x/detail"\n\t"$bumpmap" "models/x/n"\n}\n')
        textures = material.textures()
        self.assertIs(textures['$basetexture'], game)
        self.assertEqual((textures['$bumpmap'].kind, textures['$bumpmap'].name), ('game', 'models/x/n'))
        self.assertEqual(sorted(textures), ['$basetexture', '$bumpmap', '$detail'])

    def test_unnamed_in_memory_texture_cannot_be_written_by_name(self):
        material = smdl.Material(params={'$basetexture': smdl.Texture.from_pixels(pixels())})
        with self.assertRaises(ValueError):
            material.to_vmt()
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'keep.vmt'
            path.write_text('old')
            with self.assertRaises(ValueError):
                material.save(path)
            self.assertEqual(os.listdir(directory), ['keep.vmt'])  # nothing replaced, no temporary left
            self.assertEqual(path.read_text(), 'old')

    def test_save_writes_textures_beside_the_vmt_and_references_them(self):
        material = smdl.Material(name='models/x/crate', params={
            '$basetexture': smdl.Texture.from_pixels(pixels()),
            '$detail': smdl.Texture.from_pixels(pixels(7), name='shared_detail'),
        })
        material['$detail2'] = material['$detail']  # one file for one texture
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory) / 'game/materials/models/x'
            material.save(folder / 'crate.vmt', textures_dir=folder, game_dir=Path(directory) / 'game')
            self.assertEqual(sorted(os.listdir(folder)), ['crate.vmt', 'crate_basetexture.vtf', 'shared_detail.vtf'])
            self.assertEqual((folder / 'crate.vmt').read_text(),
                             '"VertexLitGeneric"\n{\n\t"$basetexture" "models/x/crate_basetexture"\n'
                             '\t"$detail" "models/x/shared_detail"\n\t"$detail2" "models/x/shared_detail"\n}\n')
            # the materials folder is found from textures_dir without game_dir
            material.save(Path(directory) / 'again.vmt', textures_dir=folder)
            self.assertIn('"models/x/crate_basetexture"', (Path(directory) / 'again.vmt').read_text())
            with self.assertRaises(ValueError):
                material.save(Path(directory) / 'out.vmt', textures_dir=Path(directory) / 'elsewhere')


@unittest.skipUnless(HAS_MATERIAL, 'material bindings not built')
class MaterialFileTests(unittest.TestCase):
    def test_from_file_edit_and_atomic_save(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'materials/models/x/body.vmt'
            path.parent.mkdir(parents=True)
            path.write_text(COMMENTED)
            material = smdl.Material.from_file(path)
            self.assertEqual((material.name, material.path), ('models/x/body', str(path)))
            material['$basetexture'] = 'models/x/other'
            material.save()
            self.assertEqual(path.read_text(), COMMENTED.replace('models/x/body"', 'models/x/other"'))
            self.assertEqual(os.listdir(path.parent), ['body.vmt'])  # the temporary file is gone

    def test_failed_save_leaves_nothing_behind(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / 'folder'
            target.mkdir()
            (target / 'other.txt').write_text('x')
            with self.assertRaises(OSError):
                smdl.Material(params={'$a': 1}).save(target)
            self.assertEqual(os.listdir(target), ['other.txt'])
            with self.assertRaises(ValueError):
                smdl.Material().save()  # no path
            with self.assertRaises(OSError):
                smdl.Material.from_file(Path(directory) / 'missing.vmt')

    def test_save_creates_missing_folders(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'a/b/new.vmt'
            smdl.Material(params={'$a': 1}).save(path)
            self.assertEqual(path.read_text(), '"VertexLitGeneric"\n{\n\t"$a" "1"\n}\n')


if __name__ == '__main__':
    unittest.main()
