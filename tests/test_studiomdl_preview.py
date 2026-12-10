import struct
import tempfile
import unittest
from pathlib import Path

from test_studiomdl import TRIANGLE_QC, TRIANGLE_SMD, smdl
from test_studiomdl_geometry import box_model


@unittest.skipUnless(smdl is not None and hasattr(smdl, 'CompiledPreview'), 'compiled preview not built')
class CompiledPreviewTests(unittest.TestCase):
    def test_compiled_bind_and_bone_motion(self):
        import numpy as np

        result = smdl.compile_qc('/virtual/tri.qc', files={
            '/virtual/tri.qc': TRIANGLE_QC, '/virtual/tri.smd': TRIANGLE_SMD,
        })
        with tempfile.TemporaryDirectory() as directory:
            result.save(directory)
            path = Path(directory) / 'models/test/tri.mdl'
            model = smdl.CompiledPreview(path)
            self.assertEqual(model.indices.shape, (1, 3))
            self.assertEqual(model.ranges, ((0, 0, 0, 0, 1),))
            self.assertEqual(model.range_eyeballs, (-1,))
            self.assertEqual(model.eyes().shape, (0, 4, 4))
            self.assertEqual(model.bone_names, ('root',))
            self.assertEqual(model.bone_parents, (-1,))
            self.assertEqual(model.controllers, ())
            pose = model.bind_pose.copy()
            bind, normals = model.deform(pose)
            np.testing.assert_allclose(bind, model.positions, atol=1e-5)
            pose[0, :, 3] += (2, 7, -3)
            moved, moved_normals = model.deform(bone_to_model=pose)
            np.testing.assert_allclose(moved, bind + (2, 7, -3), atol=1e-5)
            np.testing.assert_allclose(moved_normals, normals, atol=1e-5)
            np.testing.assert_allclose(model.deform()[0], bind, atol=1e-5)
            rotation = np.array([[0, -1, 0], [1, 0, 0], [0, 0, 1]])
            _, _, tangent, _ = model.deform(material_vertices=True)
            pose[:, :, :3] = rotation @ pose[:, :, :3]
            _, _, rotated, _ = model.deform(pose, material_vertices=True)
            np.testing.assert_allclose(rotated[:, :3], tangent[:, :3] @ rotation.T, atol=1e-5)
            np.testing.assert_array_equal(rotated[:, 3], tangent[:, 3])
            with self.assertRaises(ValueError):
                model.deform(pose.reshape(1, 12))
            pose[0, 0, 0] = np.nan
            with self.assertRaises(smdl.InvalidArgumentError):
                model.deform(pose)
            path.with_suffix('.vvd').unlink()
            with self.assertRaises(smdl.StudioMdlIOError):
                smdl.CompiledPreview(path)

    def test_flex_evaluates_compiled_rule_and_clamps_controller_units(self):
        import numpy as np

        model, mesh, _ = box_model()
        shape = mesh.geometry.add_shape('raise_top', [4, 5, 6, 7], [(0, 0, 8)] * 4, wrinkle=[0.75] * 4)
        (flex,) = mesh.add_flex('raise_top', shape).flexes
        model.add_flex_controller('raise', 'box', 0, 1)
        model.add_flex_rule(flex, 'min(raise * 2, 1)')
        with tempfile.TemporaryDirectory() as directory:
            model.compile().save(directory)
            preview = smdl.CompiledPreview(Path(directory) / 'models/test/box.mdl')
            self.assertEqual(preview.controllers, (('raise', 0, 1),))
            neutral, _ = preview.deform()
            halfway, _, _, half_wrinkle = preview.deform(controllers=[0.25], material_vertices=True)
            full, _, _, full_wrinkle = preview.deform(controllers=[5], material_vertices=True)
            self.assertAlmostEqual(np.max(np.linalg.norm(full - neutral, axis=1)), 8, places=4)
            np.testing.assert_allclose(halfway - neutral, (full - neutral) * 0.5, atol=1e-5)
            self.assertGreater(np.max(abs(full_wrinkle)), 0)
            np.testing.assert_allclose(half_wrinkle, full_wrinkle * 0.5)
            with self.assertRaises(ValueError):
                preview.deform(controllers=[0, 0])

    def test_eyes_aim_like_hlmv_and_follow_in_memory_edits(self):
        import numpy as np

        def forwards(eyes):  # iris U, V are -scale * (right, up): their cross is the look direction
            looks = np.cross(eyes[:, 3, :3], eyes[:, 2, :3])
            return looks / np.linalg.norm(looks, axis=1, keepdims=True)

        model, mesh, root = box_model()
        mesh.add_eyeball('eye', root, (0, 0, 5), 'boxmat', 2.0)
        model.add_attachment('eyes', root, (0, 0, 5))
        model.add_flex_controller('eyes_rightleft', 'eyes', -45, 45)
        model.add_flex_controller('eyes_updown', 'eyes', -45, 45)
        with tempfile.TemporaryDirectory() as directory:
            model.compile().save(directory)
            preview = smdl.CompiledPreview(Path(directory) / 'models/test/box.mdl')
        side = np.array([[0, 100, 5]], np.float32)  # 90 degrees off the eyes attachment's +x
        # Eye look: toward the camera, clamped to the engine's default 30 degree deflection
        np.testing.assert_allclose(forwards(preview.eyes(camera=side, eye_look=True))[0],
                                   (0.866, 0.5, 0), atol=1e-3)
        # Without eye look: 32 units along the attachment, turned by eyes_rightleft and still clamped
        np.testing.assert_allclose(forwards(preview.eyes(camera=side))[0], (1, 0, 0), atol=1e-4)
        preview.deform(controllers=[45, 0])
        np.testing.assert_allclose(forwards(preview.eyes(camera=side))[0], (0.866, 0.5, 0), atol=1e-3)
        preview.set_max_eye_deflection(np.cos(np.radians(10)))
        np.testing.assert_allclose(forwards(preview.eyes(camera=side))[0],
                                   (np.cos(np.radians(10)), np.sin(np.radians(10)), 0), atol=1e-3)
        # Without a camera: the stored forward (studiomdl's $defaultrotation front, -y), no target or limit
        np.testing.assert_allclose(forwards(preview.eyes())[0], (0, -1, 0), atol=1e-4)

        preview.set_eyeball(0, 0, (3, 0, 5), 4.0, pupil_scale=0.5)
        eye = preview.eyes()[0]
        np.testing.assert_allclose(eye[0, :3], (3, 0, 5), atol=1e-4)
        self.assertAlmostEqual(float(np.linalg.norm(eye[2, :3])), 2.0, places=4)  # iris scale 1 / pupil scale
        with self.assertRaises(IndexError):
            preview.set_eyeball(1, 0, (0, 0, 0), 1.0)
        with self.assertRaises(ValueError):
            preview.set_max_eye_deflection(2.0)

    @unittest.skipUnless(smdl is not None and hasattr(smdl, 'load_preview_shader'), 'preview shaders not built')
    def test_blender_shader_uses_host_bindings(self):
        def shader_archive(path, static, dynamic, *words):
            code = struct.pack(f'<{len(words)}I', *words)
            record = struct.pack('<2I', static * 4 + dynamic, len(code)) + code
            header = struct.pack('<11I', 5, 32, 4, 0, 0, 2, 0, static, 44, 0xffffffff, 52 + len(record))
            path.write_bytes(header + struct.pack('<I', 0x80000000 | len(record)) + record
                             + struct.pack('<I', 0xffffffff))

        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            with self.assertRaises(smdl.StudioMdlIOError):
                smdl.load_preview_shader(folder)
            mov = 0x02000001
            shader_archive(folder / 'vertexlit_and_unlit_generic_vs30.vcs', 0, 2,
                           0xfffe0200, mov, 0xc00f0000, 0xa0e40008, 0xffff)
            shader_archive(folder / 'vertexlit_and_unlit_generic_ps30.vcs', 4, 0,
                           0xffff0200, mov, 0x800f0800, 0xa0e40001, 0xffff)
            vs, ps = smdl.load_preview_shader(folder)
            self.assertIn('vTempPos = vc[8]', vs)
            self.assertIn('gl_Position = vTempPos;', vs)
            self.assertNotIn('vTempPos.z =', vs)
            self.assertIn('fragColor = pc[1]', ps)
            self.assertNotIn('gl_ClipVertex', vs)
            self.assertNotIn('gl_FragData', ps)

            import numpy as np

            texture = smdl.Texture.from_pixels(np.full((2, 2, 4), 127, dtype=np.uint8))
            material = smdl.Material('VertexLitGeneric', {
                '$basetexture': texture, '$translucent': 1, '>=DX90': {'$alpha': .75},
            })
            first = smdl.load_material_shader(material, folder, base_alpha=True)
            self.assertEqual((first['vertex'], first['fragment']), (vs, ps))
            self.assertIs(first['texture_objects'][0], texture)
            self.assertTrue(first['base_opacity'])
            self.assertEqual(first['alpha'], .75)
            self.assertIn(('VEC3', 'position'), first['vertex_inputs'])
            self.assertEqual(first['fragment_output'], (0, 'VEC4', 'fragColor'))

            material['$alpha'] = .5
            same_combo = smdl.load_material_shader(material, folder)
            self.assertEqual(same_combo['alpha'], .5)
            self.assertFalse(same_combo['base_opacity'])
            cache = {first['shader_key']: object()}
            self.assertIn(same_combo['shader_key'], cache)

            shader_archive(folder / 'vertexlit_and_unlit_generic_vs30.vcs', 4, 2,
                           0xfffe0200, mov, 0xc00f0000, 0xa0e40009, 0xffff)
            material['$halflambert'] = 1
            changed = smdl.load_material_shader(material, folder)
            self.assertIn('vTempPos = vc[9]', changed['vertex'])
            self.assertNotIn(changed['shader_key'], cache)
            with self.assertRaises(smdl.StudioMdlIOError):
                smdl.load_material_shader(smdl.Material(), folder)
            with self.assertRaisesRegex(ValueError, 'Patch'):
                smdl.load_material_shader(smdl.Material('Patch', {'include': 'materials/base.vmt'}), folder)
            with self.assertRaisesRegex(ValueError, 'zero to four'):
                smdl.load_material_shader(material, folder, light_count=5)
            with self.assertRaises(TypeError):
                smdl.load_material_shader({}, folder)

    @unittest.skipUnless(smdl is not None and hasattr(smdl, 'plan_preview_material'), 'preview shaders not built')
    def test_phong_plan_keeps_masks_wrinkles_and_alpha_independent(self):
        params = {'$phong': '1', '$basetexture': 'models/head', '$bumpmap': r'models\head_normal.vtf',
                  '$bumpmapalphaphongmask': '0',
                  '$compress': 'models/compress', '$phongexponenttexture': 'models/exponent',
                  '$envmap': 'env_cubemap', '$alpha': '.5', '$alphatest': '1', '$alphatestreference': '.75',
                  '$ambientocclusion': '.5'}
        plan = smdl.plan_preview_material('VertexLitGeneric', params, True, 4)
        self.assertEqual(plan['combo'][3:], ('phong_ps30', 64577, 16, True))  # TOOL_MODE: SFM's SSAO combos
        self.assertEqual((plan['occlusion_unit'], plan['screen_pc'], dict(plan['pc'])[11][3]), (15, 32, .5))
        textures = {texture[0]: texture[1:] for texture in plan['textures']}
        self.assertEqual(textures[3][:4], ('models/head_normal', False, False, True))
        self.assertEqual(textures[11], textures[3])
        self.assertEqual(textures[12], textures[3])
        self.assertEqual(textures[8][:3], ('hlmv/cubemap', True, True))
        self.assertEqual((plan['alpha_test'], plan['alpha'], plan['base_opacity'], plan['blend']), (.75, .5, True, 'ALPHA'))
        with self.assertRaises(ValueError):
            smdl.plan_preview_material('VertexLitGeneric', params, True, 5)

    @unittest.skipUnless(smdl is not None and hasattr(smdl, 'plan_preview_material'), 'preview shaders not built')
    def test_phong_albedo_tint_and_envmap_mask_keep_normal_alpha(self):
        params = {'$phong': '1', '$bumpmap': 'models/normal', '$envmap': 'env_cubemap',
                  '$normalmapalphaenvmapmask': '1', '$bumpmapalphaphongmask': '0',
                  '$phongexponenttexture': 'models/exponent', '$phongalbedotint': '1'}
        plan = smdl.plan_preview_material('VertexLitGeneric', params, True, 1)
        self.assertEqual(dict(plan['pc'])[2][3], 1.0)
        self.assertEqual(dict(plan['pc'])[26][:3], (-1.0, 0.0, 0.0))
        self.assertFalse(next(t for t in plan['textures'] if t[0] == 3)[4])

        params['$phongtint'] = '[0.2 0.4 0.8]'
        params.pop('$envmap')
        plan = smdl.plan_preview_material('VertexLitGeneric', params, True, 1)
        self.assertNotIn(2, dict(plan['pc']))
        self.assertAlmostEqual(dict(plan['pc'])[26][0], 0.2)
        self.assertTrue(next(t for t in plan['textures'] if t[0] == 3)[4])

    @unittest.skipUnless(smdl is not None and hasattr(smdl, 'plan_preview_material'), 'preview shaders not built')
    def test_explicit_envmap_mask_uses_the_existing_shader_permutation(self):
        params = {'$envmap': 'env_cubemap', '$envmapmask': 'models/mask'}
        expected = smdl.plan_preview_material('VertexLitGeneric', params, True, 1)
        both = smdl.plan_preview_material('VertexLitGeneric', {**params, '$basealphaenvmapmask': '1'}, True, 1)
        self.assertEqual(both['combo'], expected['combo'])
        self.assertIn((4, 'models/mask'), [texture[:2] for texture in both['textures']])

    @unittest.skipUnless(smdl is not None and hasattr(smdl, 'plan_preview_material'), 'preview shaders not built')
    def test_eye_plans_bind_eyeball_rows_and_refract_textures(self):
        refract = smdl.plan_preview_material('EyeRefract', {'$iris': 'models/iris', '$dilation': '.25'}, False, 2)
        self.assertEqual(refract['combo'][:4:3], ('eye_refract_vs30', 'eye_refract_ps30'))
        self.assertEqual(refract['combo'][5], 4)  # NUM_LIGHTS weight 2
        textures = {texture[0]: texture[1:4] for texture in refract['textures']}
        self.assertEqual(textures[1], ('models/iris', True, False))
        self.assertEqual(textures[2], ('hlmv/cubemap', True, True))
        self.assertEqual(sorted(textures), [0, 1, 2, 3, 4, 8])
        self.assertEqual((refract['eye_vc'], refract['eye_pc']), (((48, 0), (50, 2), (51, 3)), ((1, 0), (2, 2), (3, 3))))
        self.assertEqual((refract['camera_pc'], refract['lights_pc'], refract['luminance_pc']), (4, 20, 10))
        self.assertEqual(dict(refract['pc'])[0][0], .25)
        eyes = smdl.plan_preview_material('Eyes', {}, False, 1)
        self.assertEqual(eyes['combo'][:4:3], ('eyes_vs30', 'eyes_ps30'))
        self.assertIn((49, 1), eyes['eye_vc'])
        self.assertEqual(eyes['camera_pc'], 11)
        self.assertEqual(smdl.plan_preview_material('Eyes', {}, False, 0)['combo'], eyes['combo'])
        unlit_refract = smdl.plan_preview_material('EyeRefract', {'$iris': 'models/iris'}, False, 0)
        self.assertEqual(unlit_refract['combo'][2:6:3], (0, 0))
