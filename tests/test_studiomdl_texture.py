import tempfile
import unittest
from pathlib import Path

from test_studiomdl import smdl

try:
    import numpy as np
    from pylib.vtf import ImageFormat, TextureFlags, VTFFile
except ImportError:
    np = None


def checker(height=8, width=8):
    pixels = np.zeros((height, width, 4), np.uint8)
    pixels[..., 0] = np.arange(width) * 255 // max(width - 1, 1)
    pixels[..., 1] = (np.arange(height) * 255 // max(height - 1, 1))[:, None]
    pixels[..., 3] = 255
    return pixels


def parse(data):
    vtf = VTFFile()
    vtf.load_bytes(data)
    return vtf


@unittest.skipUnless(smdl is not None and hasattr(smdl, 'Texture') and np is not None, 'texture API not built')
class TextureTests(unittest.TestCase):
    def test_from_pixels_encodes_rgba8888_with_flags_and_mips(self):
        pixels = checker()
        texture = smdl.Texture.from_pixels(pixels, name='models/x/body', normal=True, clamp_s=True)
        self.assertEqual((texture.kind, texture.name, texture.revision, texture.width, texture.height),
                         ('pixels', 'models/x/body', 1, 8, 8))
        vtf = parse(texture.to_vtf_bytes())
        self.assertEqual((vtf.width, vtf.height, vtf.mipmap_count, vtf.face_count), (8, 8, 4, 1))
        self.assertEqual(vtf.format, ImageFormat.RGBA8888)
        self.assertEqual(vtf.get_data(0, 0, 0, 0), pixels.tobytes())
        self.assertTrue(vtf.flags & TextureFlags.SRGB)  # default
        self.assertTrue(vtf.flags & TextureFlags.NORMAL)
        self.assertTrue(vtf.flags & TextureFlags.CLAMPS)
        self.assertFalse(vtf.flags & TextureFlags.CLAMPT)

    def test_flags_follow_the_options(self):
        vtf = parse(smdl.Texture.from_pixels(checker(), srgb=False, clamp_t=True, mipmaps=False).to_vtf_bytes())
        self.assertFalse(vtf.flags & TextureFlags.SRGB)
        self.assertTrue(vtf.flags & TextureFlags.CLAMPT)
        self.assertEqual(vtf.mipmap_count, 1)

    def test_cubemap_faces_keep_their_order(self):
        faces = np.stack([np.full((4, 4, 4), 40 * i + 10, np.uint8) for i in range(6)])
        vtf = parse(smdl.Texture.from_pixels(faces).to_vtf_bytes())
        self.assertEqual(vtf.face_count, 6)
        self.assertTrue(vtf.flags & TextureFlags.ENVMAP)
        for i in range(6):
            self.assertEqual(vtf.get_data(0, i, 0, 0), faces[i].tobytes())

    def test_non_power_of_two_sizes_are_kept(self):
        pixels = checker(5, 3)
        texture = smdl.Texture.from_pixels(pixels)
        self.assertEqual((texture.width, texture.height), (3, 5))
        vtf = parse(texture.to_vtf_bytes())
        self.assertEqual((vtf.width, vtf.height), (3, 5))
        self.assertEqual(vtf.get_data(0, 0, 0, 0), pixels.tobytes())
        self.assertGreater(vtf.mipmap_count, 1)

    def test_transcoding_keeps_every_frame_and_slice(self):
        frames = VTFFile()
        frames.create(4, 4, 3, 1, 1, ImageFormat.RGBA8888, True, False)
        for i in range(3):
            frames.set_data(i, 0, 0, 0, bytes([10 * i + 5]) * 64)
        out = parse(smdl.Texture.from_vtf_bytes(frames.to_bytes()).to_vtf_bytes(mipmaps=False))
        self.assertEqual(out.frame_count, 3)
        for i in range(3):
            self.assertEqual(out.get_data(i, 0, 0, 0), bytes([10 * i + 5]) * 64)
        volume = VTFFile()
        volume.create(4, 4, 1, 1, 3, ImageFormat.RGBA8888, True, False)
        for i in range(3):
            volume.set_data(0, 0, i, 0, bytes([20 * i + 7]) * 64)
        out = parse(smdl.Texture.from_vtf_bytes(volume.to_bytes()).to_vtf_bytes(mipmaps=False))
        for i in range(3):
            self.assertEqual(out.get_data(0, 0, i, 0), bytes([20 * i + 7]) * 64)

    def test_transcoding_a_layout_that_cannot_be_encoded_fails(self):
        volume = VTFFile()
        volume.create(4, 4, 1, 1, 2, ImageFormat.RGBA8888, True, True)
        with self.assertRaises(ValueError):
            smdl.Texture.from_vtf_bytes(volume.to_bytes()).to_vtf_bytes(format=ImageFormat.DXT1)
        both = VTFFile()
        both.create(4, 4, 2, 6, 1, ImageFormat.RGBA8888, True, False)
        with self.assertRaises(ValueError):
            smdl.Texture.from_vtf_bytes(both.to_bytes()).to_vtf_bytes(mipmaps=False)

    def test_float_pixels_are_clamped_and_quantized_as_declared(self):
        pixels = np.array([[[0.0, 0.5, 1.0, 2.0], [-1.0, 0.25, 0.75, 1.0]]], np.float32)
        data = parse(smdl.Texture.from_pixels(pixels, mipmaps=False).to_vtf_bytes()).get_data(0, 0, 0, 0)
        # 2x1 -> 2x1 (both powers of two)
        self.assertEqual(list(data), [0, 128, 255, 255, 0, 64, 191, 255])

    def test_invalid_pixels_are_rejected(self):
        with self.assertRaises(TypeError):
            smdl.Texture.from_pixels(np.zeros((4, 4, 4), np.float64))
        with self.assertRaises(TypeError):
            smdl.Texture.from_pixels([[[0, 0, 0, 0]]])
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.zeros((4, 4, 3), np.uint8))
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.zeros((4, 4), np.uint8))
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.zeros((0, 4, 4), np.uint8))
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.zeros((5, 4, 4, 4), np.uint8))
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.zeros((6, 4, 8, 4), np.uint8))
        with self.assertRaises(ValueError):
            smdl.Texture.from_pixels(np.full((4, 4, 4), np.nan, np.float32))

    def test_non_contiguous_pixels_are_read_row_by_row(self):
        pixels = checker(8, 8)
        flipped = pixels[:, ::-1]
        data = parse(smdl.Texture.from_pixels(flipped, mipmaps=False).to_vtf_bytes()).get_data(0, 0, 0, 0)
        self.assertEqual(data, np.ascontiguousarray(flipped).tobytes())

    def test_update_replaces_content_keeping_options(self):
        texture = smdl.Texture.from_pixels(checker(), normal=True, srgb=False)
        texture.update(checker(16, 32))
        self.assertEqual((texture.revision, texture.width, texture.height), (2, 32, 16))
        vtf = parse(texture.to_vtf_bytes())
        self.assertEqual((vtf.width, vtf.height), (32, 16))
        self.assertTrue(vtf.flags & TextureFlags.NORMAL)
        self.assertFalse(vtf.flags & TextureFlags.SRGB)
        with self.assertRaises(ValueError):
            texture.update(np.zeros((4, 4, 3), np.uint8))
        self.assertEqual(texture.revision, 2)

    def test_name_is_assignable(self):
        texture = smdl.Texture.from_pixels(checker())
        self.assertEqual(texture.name, '')
        texture.name = 'a/b'
        self.assertEqual(texture.name, 'a/b')
        with self.assertRaises(TypeError):
            texture.name = 3

    def test_vtf_bytes_roundtrip_keeps_flags_and_is_updatable(self):
        source = parse(smdl.Texture.from_pixels(checker(), clamp_s=True).to_vtf_bytes())
        source.set_flag(TextureFlags.TRILINEAR, True)
        data = source.to_bytes()
        texture = smdl.Texture.from_vtf_bytes(data, name='x')
        self.assertEqual((texture.kind, texture.name, texture.width, texture.height), ('vtf', 'x', 8, 8))
        self.assertEqual(texture.to_vtf_bytes(), data)
        texture.update(checker(4, 4))
        vtf = parse(texture.to_vtf_bytes())
        self.assertEqual((vtf.width, vtf.height), (4, 4))
        for flag in (TextureFlags.TRILINEAR, TextureFlags.CLAMPS, TextureFlags.SRGB):
            self.assertTrue(vtf.flags & flag)
        with self.assertRaises(ValueError):
            smdl.Texture.from_vtf_bytes(b'not a vtf')

    def test_to_vtf_bytes_reencodes_format_and_mipmaps(self):
        texture = smdl.Texture.from_pixels(checker(), normal=True)
        vtf = parse(texture.to_vtf_bytes(format=ImageFormat.DXT1, mipmaps=False))
        self.assertEqual((vtf.format, vtf.mipmap_count), (ImageFormat.DXT1, 1))
        self.assertTrue(vtf.flags & TextureFlags.NORMAL)
        self.assertEqual(parse(texture.to_vtf_bytes(mipmaps=False)).mipmap_count, 1)
        with self.assertRaises(ValueError):
            texture.to_vtf_bytes(format=9999)

    def test_file_texture_is_read_lazily_and_reloaded_on_request(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'tex.vtf'
            first = smdl.Texture.from_pixels(checker(8, 8))
            first.save(path)
            texture = smdl.Texture.from_file(path)
            self.assertEqual((texture.kind, texture.name, texture.revision, texture.width, texture.height),
                             ('file', '', 1, None, None))
            before = path.read_bytes()
            self.assertEqual(texture.to_vtf_bytes(), before)
            smdl.Texture.from_pixels(checker(16, 4)).save(path)
            self.assertEqual(texture.to_vtf_bytes(), before)
            texture.reload()
            self.assertEqual((texture.revision, texture.width, texture.height), (2, 4, 16))
            self.assertEqual(texture.to_vtf_bytes(), path.read_bytes())
            with self.assertRaises(TypeError):
                texture.update(checker())
            path.write_bytes(b'garbage')
            with self.assertRaises(ValueError):
                texture.reload()
            self.assertEqual(texture.revision, 2)
            path.unlink()
            with self.assertRaises(OSError):
                texture.reload()
            with self.assertRaises(OSError):
                smdl.Texture.from_file(path).to_vtf_bytes()

    def test_file_texture_is_named_after_its_path_below_materials(self):
        self.assertEqual(smdl.Texture.from_file('/g/Materials/Models/X/body.VTF').name, 'Models/X/body')
        self.assertEqual(smdl.Texture.from_file('/g/materials/a/materials/b.vtf').name, 'b')
        self.assertEqual(smdl.Texture.from_file('/g/textures/b.vtf').name, '')

    def test_save_is_atomic_and_leaves_no_temporary_files(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'out.vtf'
            path.write_bytes(b'old')
            texture = smdl.Texture.from_pixels(checker())
            texture.save(path)
            self.assertEqual(path.read_bytes(), texture.to_vtf_bytes())
            self.assertEqual([p.name for p in Path(directory).iterdir()], ['out.vtf'])
            texture.save(path, format=ImageFormat.DXT1, mipmaps=False)
            self.assertEqual(parse(path.read_bytes()).format, ImageFormat.DXT1)
            with self.assertRaises(OSError):
                texture.save(Path(directory) / 'missing' / 'out.vtf')
            self.assertEqual([p.name for p in Path(directory).iterdir()], ['out.vtf'])

    def test_game_texture_has_no_data_until_a_viewer_resolves_it(self):
        texture = smdl.Texture.from_game('models/x/body')
        self.assertEqual((texture.kind, texture.name, texture.revision, texture.width, texture.height),
                         ('game', 'models/x/body', 1, None, None))
        with self.assertRaises(ValueError):
            texture.to_vtf_bytes()
        with self.assertRaises(TypeError):
            texture.update(checker())
        texture.reload()
        self.assertEqual(texture.revision, 2)
        with self.assertRaises(TypeError):
            smdl.Texture.from_pixels(checker()).reload()


if __name__ == '__main__':
    unittest.main()
