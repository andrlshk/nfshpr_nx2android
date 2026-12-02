"""Tests for MediaTek / Mali PanVK 1.4.363 integration, crash fixes, and launcher config."""
import hashlib
import json
import re
import struct
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
NX_ANDROID = REPO_ROOT / "nx2android" / "nxnative" / "dm" / "android"
LAUNCHER = REPO_ROOT / "launcher"


class PanvkMediatekSupportTests(unittest.TestCase):
    def test_panvk_binaries_verified_aarch64_elf(self):
        extra = LAUNCHER / "extra_libs"
        manifest_path = extra / "PanVK-MANIFEST.json"
        self.assertTrue(manifest_path.is_file(), f"Missing PanVK manifest: {manifest_path}")
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        expected = {
            "libvulkan_panfrost.so": (24355056, "04bde80d79916b6934fda15cc2aeb0a59e2a395a4eb564f3a7dece35d5e54492"),
            "libvulkan_panfrost_jm.so": (24354736, "a9906207e384860bba518e044c581a687e8228c016c549111fbba16b93876451"),
        }
        for fname, (size, digest) in expected.items():
            self.assertEqual(manifest["files"][fname]["bytes"], size)
            self.assertEqual(manifest["files"][fname]["sha256"], digest)
        missing = [fname for fname in expected if not (extra / fname).is_file()]
        if missing:
            self.skipTest(
                f"Gitignored PanVK .so binaries not fetched locally ({', '.join(missing)}); "
                "run `python launcher/fetch_panvk.py` to download and verify them."
            )
        for fname, (size, digest) in expected.items():
            p = extra / fname
            data = p.read_bytes()
            self.assertEqual(len(data), size)
            self.assertEqual(hashlib.sha256(data).hexdigest(), digest)
            self.assertEqual(data[:6], b"\x7fELF\x02\x01")
            self.assertEqual(struct.unpack_from("<HH", data, 16), (3, 183))
            self.assertIn(b"vk_icdGetInstanceProcAddr", data)

    def test_core_panvk_crash_fixes_and_guards(self):
        core = (NX_ANDROID / "gfx_vk_core.c").read_text(encoding="utf-8")
        # 1. /dev/mali0 and page-size checks + MESA_GRALLOC_LINEAR before adrenotools load
        self.assertIn('access("/dev/mali0", R_OK | W_OK)', core)
        self.assertIn('setenv("MESA_GRALLOC_LINEAR", lin, 1)', core)
        self.assertIn('setenv("R10_PANVK_DEFER_OCCLUSION"', core)
        # 2. Safe conditional pNext chain (fu8 is NOT unconditionally chained)
        self.assertIn("if (has_u8) { fu8.pNext = ext_chain;", core)
        self.assertNotIn("fxf.pNext = &fu8;", core)
        # 3. PanVK feature sanitization + driver offload affinity
        self.assertIn("if (V.is_panvk) {", core)
        self.assertIn("f11.protectedMemory = 0;", core)
        self.assertIn("dm_perf_driver_offload_begin();", core)
        self.assertIn("dm_perf_driver_offload_end();", core)
        # 4. AHB zero-copy null/extension guard
        self.assertIn("if (!V.has_ahb || !vkGetAndroidHardwareBufferPropertiesANDROID)", core)
        # 5. Host query reset and per-driver pipeline cache
        self.assertIn("vkResetQueryPool(V.dev, g_tsq", core)
        self.assertIn('vk_driver_cache_path(path, sizeof path, root, "vk_pipeline_cache")', core)

    def test_render_optimizations_in_tex_exec_present(self):
        tex = (NX_ANDROID / "gfx_vk_tex.c").read_text(encoding="utf-8")
        exe = (NX_ANDROID / "gfx_vk_exec.c").read_text(encoding="utf-8")
        pres = (NX_ANDROID / "gfx_vk_present.c").read_text(encoding="utf-8")

        self.assertIn("void vk_tex_prepare_attach(", tex)
        self.assertIn("im->needs_zero = 1;", tex)
        self.assertIn("if (V.opt_defer_clears) {", exe)
        self.assertIn("static int fmt_can_blend(VkFormat fmt)", exe)
        self.assertIn("VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT", exe)
        self.assertIn('vk_driver_cache_path(path, sizeof path, root, "vk_pipelines")', exe)
        self.assertIn("falling back to FIFO", pres)

    def test_launcher_panvk_config_and_packaging(self):
        java = (LAUNCHER / "src/org/nx2a/nfshpr/launcher/MainActivity.java").read_text(encoding="utf-8")
        html = (LAUNCHER / "assets/index.html").read_text(encoding="utf-8")
        build = (LAUNCHER / "build_launcher.py").read_text(encoding="utf-8")

        self.assertIn('new File("/dev/mali0")', java)
        self.assertIn('o.put("panvkSupported", panvkSupported)', java)
        self.assertIn("libvulkan_panfrost_jm.so", html)
        self.assertIn("MESA_GRALLOC_LINEAR=", html)
        self.assertIn("DM_PANVK_DEFER_CLEARS=", html)
        self.assertIn("DM_PANVK_HOST_QUERY_RESET=", html)
        self.assertIn("DM_VK_NATIVE_R32F=", html)
        self.assertIn("state.graphics.vulkanDriver = stInfo.panvkSupported ? 'panvk' : 'system'", html)
        self.assertIn('"libvulkan_panfrost.so"', build)
        self.assertIn('"libvulkan_panfrost_jm.so"', build)

    def test_no_game_specific_code_in_dm_android(self):
        # Verify architecture rule #1 still holds on all files we touched
        for name in ("gfx_vk.h", "gfx_vk_core.c", "gfx_vk_tex.c", "gfx_vk_exec.c", "gfx_vk_present.c", "perf_android.c"):
            src = (NX_ANDROID / name).read_text(encoding="utf-8")
            code = re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", src, flags=re.S))
            self.assertIsNone(re.search(r"0100[0-9A-Fa-f]{12}", code), f"Title ID leaked into {name}")


if __name__ == "__main__":
    unittest.main()
