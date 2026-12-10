"""Live in-memory assets through two independent HLMV contexts."""
import os
import tempfile
import unittest
from pathlib import Path

import numpy as np

try:
    from pylib import studiomdl as s
except ImportError:
    s = None

SHADERS = os.getenv('HLMV_HEADLESS_SHADERS')


@unittest.skipUnless(SHADERS and hasattr(s, 'OffscreenViewer'), 'requires HLMV_HEADLESS_SHADERS and offscreen HLMV')
class OffscreenMaterialTests(unittest.TestCase):
    def viewer(self, material, game_dir=None):
        viewer = s.OffscreenViewer(64, 64, SHADERS)
        viewer.load_mesh([[-10, 0, -10], [10, 0, -10], [10, 0, 10], [-10, 0, 10]],
                         [[0, -1, 0]] * 4, [[0, 1, 2], [0, 2, 3]],
                         [[0, 0], [1, 0], [1, 1], [0, 1]], materials=[material], game_dir=game_dir)
        view = [[1, 0, 0, 0], [0, 0, 1, 0], [0, -1, 0, -30], [0, 0, 0, 1]]
        projection = [[2, 0, 0, 0], [0, 2, 0, 0], [0, 0, -1.02, -2.02], [0, 0, -1, 0]]
        viewer.set_view_projection(view, projection)
        return viewer

    @staticmethod
    def pixel(viewer):
        return viewer.render()[0][32, 32, :3]

    def test_shared_asset_revision_and_failed_edit(self):
        texture = s.Texture.from_pixels(np.full((4, 4, 4), [255, 255, 0, 255], dtype=np.uint8))
        material = s.Material('UnlitGeneric', {'$basetexture': texture, '$nocull': 1}, name='swatch')
        one, two = self.viewer(material), self.viewer(material)
        self.assertIs(one.material('swatch'), material)
        self.assertIs(two.materials()[0]['material'], material)
        np.testing.assert_array_equal(self.pixel(one), [255, 255, 0])
        np.testing.assert_array_equal(self.pixel(two), [255, 255, 0])

        material['$color'] = [1, 0, 1]
        np.testing.assert_array_equal(self.pixel(one), [255, 0, 0])
        texture.update(np.full((8, 8, 4), [0, 255, 255, 255], dtype=np.uint8))
        np.testing.assert_array_equal(self.pixel(one), [0, 0, 255])
        np.testing.assert_array_equal(self.pixel(two), [0, 0, 255])

        material.shader = 'NotARealShader'
        np.testing.assert_array_equal(self.pixel(one), [0, 0, 255])
        self.assertIn('NotARealShader', one.materials()[0]['error'])
        material.shader = 'UnlitGeneric'
        np.testing.assert_array_equal(self.pixel(one), [0, 0, 255])
        self.assertFalse(one.materials()[0]['error'])

    def test_cubemap_upload_survives_failed_2d_replacement(self):
        faces = np.full((6, 4, 4, 4), [255, 0, 0, 255], dtype=np.uint8)
        cube = s.Texture.from_pixels(faces)
        material = s.Material('UnlitGeneric', {'$envmap': cube, '$color': [0, 0, 0], '$nocull': 1})
        viewer = self.viewer(material)
        reflected = self.pixel(viewer)
        self.assertGreater(reflected[0], 180)
        self.assertLess(reflected[1], 40)
        cube.update(faces[0].copy())
        np.testing.assert_array_equal(self.pixel(viewer), reflected)
        self.assertIn('cube map', viewer.materials()[0]['error'])

    def test_normal_alpha_masks_cubemap_with_and_without_phong(self):
        base = s.Texture.from_pixels(np.full((4, 4, 4), [0, 0, 0, 255], dtype=np.uint8))
        normal = s.Texture.from_pixels(np.full((4, 4, 4), [128, 128, 255, 0], dtype=np.uint8))
        cube = s.Texture.from_pixels(np.full((6, 4, 4, 4), [255, 0, 0, 255], dtype=np.uint8))
        for phong in (0, 1):
            with self.subTest(phong=phong):
                material = s.Material('VertexLitGeneric', {
                    '$basetexture': base, '$bumpmap': normal, '$envmap': cube,
                    '$normalmapalphaenvmapmask': 0, '$phong': phong, '$nocull': 1,
                })
                viewer = self.viewer(material)
                viewer.set_light((0, 1, 0), (0, 0, 0), (0, 0, 0))
                self.assertGreater(self.pixel(viewer)[0], 180)
                material['$normalmapalphaenvmapmask'] = 1
                self.assertLess(self.pixel(viewer)[0], 20)

    def test_file_texture_is_shared_until_reload(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'sample.vtf'
            red = np.full((4, 4, 4), [255, 0, 0, 255], dtype=np.uint8)
            green = np.full((8, 8, 4), [0, 255, 0, 255], dtype=np.uint8)
            s.Texture.from_pixels(red).save(path)
            texture = s.Texture.from_file(path)
            material = s.Material('UnlitGeneric', {'$basetexture': texture, '$nocull': 1})
            one = self.viewer(material)
            np.testing.assert_array_equal(self.pixel(one), [255, 0, 0])
            self.assertEqual((texture.width, texture.height), (4, 4))
            s.Texture.from_pixels(green).save(path)
            two = self.viewer(material)
            np.testing.assert_array_equal(self.pixel(two), [255, 0, 0])
            texture.reload()
            np.testing.assert_array_equal(self.pixel(one), [0, 255, 0])
            np.testing.assert_array_equal(self.pixel(two), [0, 255, 0])

    def test_game_texture_scope_and_restore_file_material(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            texture = s.Texture.from_game('sample')
            self.assertIsNone(texture.width)
            material = s.Material('UnlitGeneric', {'$basetexture': texture, '$nocull': 1})
            for name, color in [('red', (255, 0, 0, 255)), ('green', (0, 255, 0, 255))]:
                directory = root / name / 'materials'
                directory.mkdir(parents=True)
                s.Texture.from_pixels(np.full((4, 4, 4), color, dtype=np.uint8)).save(directory / 'sample.vtf')
                (directory / 'swatch.vmt').write_text('UnlitGeneric { "$nocull" "1" "$color" "[0 0 1]" }', encoding='utf-8')
            left, right = (self.viewer('swatch', root / name) for name in ('red', 'green'))
            original = left.material(0)
            self.assertEqual(Path(original.path), root / 'red' / 'materials' / 'swatch.vmt')
            np.testing.assert_array_equal(self.pixel(left), [0, 0, 255])
            self.assertFalse(left.set_material(0, material)['error'])
            self.assertFalse(right.set_material('swatch', material)['error'])
            self.assertEqual((texture.width, texture.height), (4, 4))
            np.testing.assert_array_equal(self.pixel(left), [255, 0, 0])
            np.testing.assert_array_equal(self.pixel(right), [0, 255, 0])
            restored = left.set_material(0, None)['material']
            self.assertEqual(restored.path, original.path)
            np.testing.assert_array_equal(self.pixel(left), [0, 0, 255])
            restored['$color'] = [1, 0, 1]
            np.testing.assert_array_equal(self.pixel(left), [255, 0, 255])

    def test_ambient_occlusion_darkens_phong_corner_by_material_strength(self):
        base = s.Texture.from_pixels(np.full((4, 4, 4), [200, 200, 200, 255], dtype=np.uint8))

        def column(strength, enabled):
            params = {'$basetexture': base, '$phong': 1, '$nocull': 1}
            if strength is not None:
                params['$ambientocclusion'] = strength
            material = s.Material('VertexLitGeneric', params)
            viewer = s.OffscreenViewer(64, 64, SHADERS)
            # A wall facing the camera standing on a floor: SSAO darkens the inside corner only.
            viewer.load_mesh([[-10, 0, -10], [10, 0, -10], [10, 0, 10], [-10, 0, 10],
                              [-10, -20, -10], [10, -20, -10], [10, 0, -10], [-10, 0, -10]],
                             [[0, -1, 0]] * 4 + [[0, 0, 1]] * 4, [[0, 1, 2], [0, 2, 3], [4, 5, 6], [4, 6, 7]],
                             [[0, 0], [1, 0], [1, 1], [0, 1]] * 2, materials=[material])
            viewer.set_view_projection([[1, 0, 0, 0], [0, 0, 1, 0], [0, -1, 0, -30], [0, 0, 0, 1]],
                                       [[2, 0, 0, 0], [0, 2, 0, 0], [0, 0, -1.02, -2.02], [0, 0, -1, 0]])
            viewer.set_light((0, 1, 0), (0, 0, 0), (0.5, 0.5, 0.5))
            viewer.set_ambient_occlusion(enabled)
            return viewer.render()[0][:, 32, 0].astype(int)  # rows run bottom-up: the corner is near row 11

        plain = column(1, False)
        occluded = column(1, True)
        self.assertLess(occluded[10], plain[10] - 20)  # wall just above the corner
        self.assertEqual(occluded[32], plain[32])  # wall centre, beyond the sample radius
        np.testing.assert_array_equal(column(0, True), plain)  # $ambientocclusion 0 ignores the buffer
        np.testing.assert_array_equal(column(None, True), occluded)  # unset: SFM's tools-mode default of 1
