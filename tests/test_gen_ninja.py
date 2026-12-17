import os
import importlib.util
import subprocess
import tempfile
import unittest
from unittest import mock
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def generated_ninja_text(clear_run: bool = False) -> str:
    with tempfile.NamedTemporaryFile(suffix=".ninja") as out:
        env = os.environ.copy()
        if clear_run:
            env["OPENXJ380CONFIG_CLEAR_RUN"] = "1"
        else:
            env.pop("OPENXJ380CONFIG_CLEAR_RUN", None)
        subprocess.run(
            ["python3", "tools/gen_ninja.py", "--out", out.name],
            cwd=ROOT,
            check=True,
            env=env,
        )
        return Path(out.name).read_text(encoding="utf-8")


class GenNinjaDependencyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = generated_ninja_text()

    def test_xapi_objects_use_compiler_depfiles(self) -> None:
        self.assertIn("rule xapi_cxx\n", self.text)
        self.assertIn("depfile = $out.d\n", self.text)
        self.assertIn("deps = gcc\n", self.text)

    def test_product_shared_xapi_exports_language_and_dropdown_helpers(self) -> None:
        for name in ("xi18n", "xlanguage", "xdropdown"):
            self.assertIn(f"build out/xapi-shared/{name}.cpp.o: xapi_shared_cxx user/xapi/{name}.cpp", self.text)
        catalog = self.text.split("build out/i18n/catalog.h:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("user/xphoton/translations/zh_CN.json", catalog)
        self.assertIn("user/browser/translations/en_US.json", catalog)

    def test_user_objects_use_compiler_depfiles(self) -> None:
        self.assertIn("rule user_cxx_custom\n", self.text)
        self.assertIn("rule user_cc_custom\n", self.text)
        self.assertIn("rule browser_hosted_cxx\n", self.text)
        self.assertIn("out/ccompat-demo.elf.o", self.text)
        self.assertIn("-std=c11 -fno-stack-protector -fno-strict-aliasing -fshort-wchar -nostdinc -I ./user/xapi/include -MMD -MP", self.text)

    def test_xml_viewer_is_built_and_installed(self) -> None:
        self.assertIn("build out/xmlviewer.elf.o:", self.text)
        self.assertIn("build out/xmlviewer.elf: user_ld", self.text)
        all_target = next(line for line in self.text.splitlines() if line.startswith("build all: phony"))
        self.assertIn("out/xmlviewer.elf", all_target)
        spec = importlib.util.spec_from_file_location("i18n_image_staging", ROOT / "tools/ninja_build.py")
        staging = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(staging)
        with tempfile.TemporaryDirectory(prefix="xj380-xml-staging-") as directory:
            destination = Path(directory)
            with mock.patch.object(staging, "copy_app") as copy, \
                 mock.patch.object(staging, "copy_native_rtld"), \
                 mock.patch.object(staging, "copy_epf_rtld"), mock.patch.object(staging, "cp"):
                staging.copy_system_apps(destination)
            copy.assert_any_call(destination, "xmlviewer.elf", "apps/builtin/xmlviewer")

    def test_graphics_performance_app_and_diagnostics_are_packaged(self) -> None:
        self.assertIn("build out/gfxperf.elf: user_ld", self.text)
        self.assertIn("include/graphics/perf_abi.h", next(
            row for row in self.text.splitlines() if row.startswith("build out/gfxperf.elf.o:")))
        for source in ("perf.cpp", "perf_device.cpp"):
            self.assertIn("graphics/" + source, self.text)
        for target in ("all: phony", "vdisk XJ380.img:", "installer.system.stage "):
            row = next(line for line in self.text.splitlines() if line.startswith("build " + target))
            self.assertIn("out/gfxperf.elf", row)
        spec = importlib.util.spec_from_file_location("gfxperf_staging", ROOT / "tools/ninja_build.py")
        staging = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(staging)
        with tempfile.TemporaryDirectory(prefix="xj380-gfxperf-staging-") as directory:
            destination = Path(directory)
            with mock.patch.object(staging, "copy_app") as copy, \
                 mock.patch.object(staging, "copy_native_rtld"), \
                 mock.patch.object(staging, "copy_epf_rtld"), mock.patch.object(staging, "cp") as cp:
                staging.copy_system_apps(destination)
            copy.assert_any_call(destination, "gfxperf.elf", "apps/gfxperf")
            cp.assert_any_call(ROOT / "docs/GRAPHICS_PERFORMANCE.md", destination / "apps/gfxperf/README.md")

    def test_stardust_objects_keep_compiler_depfile_flags(self) -> None:
        self.assertIn("rule stardust_cxx\n", self.text)
        self.assertIn("build out/stardustui/helloworld/obj/helloworld.o: stardust_cxx", self.text)
        self.assertIn("-Iframeworks/StardustUI/includes -DXJ380 -O", self.text)
        self.assertIn("-Wno-write-strings -MMD -MP\n", self.text)


class GenNinjaLogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = generated_ninja_text()

    def test_compile_rules_use_bracketed_concise_descriptions(self) -> None:
        self.assertIn("description = \x1b[1;35m[ASM]\x1b[0m $in -> $out\n", self.text)
        self.assertIn("description = \x1b[1;32m[CC]\x1b[0m $in -> $out\n", self.text)
        self.assertIn("description = \x1b[1;36m[CXX]\x1b[0m $in -> $out\n", self.text)
        self.assertNotIn("description = CPP $in -> $out\n", self.text)

    def test_link_and_utility_rules_keep_short_action_labels(self) -> None:
        self.assertIn("description = \x1b[1;33m[LD]\x1b[0m $out\n", self.text)
        self.assertIn("description = \x1b[1;34m[CP]\x1b[0m $in -> $out\n", self.text)
        self.assertIn("description = \x1b[1;35m[GEN]\x1b[0m build.ninja\n", self.text)
        self.assertNotIn("description = LINK $out\n", self.text)
        self.assertNotIn("LINK browser objects", self.text)


class GenNinjaDiagnosticColorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = generated_ninja_text()

    def test_compiler_diagnostics_force_color_under_ninja(self) -> None:
        self.assertIn("DIAGNOSTIC_COLOR = -fdiagnostics-color=always\n", self.text)
        self.assertIn("C_FLAGS = $DIAGNOSTIC_COLOR $OPT_FLAG", self.text)
        self.assertIn("CPP_FLAGS = $DIAGNOSTIC_COLOR $OPT_FLAG", self.text)
        self.assertIn("$user_cxx $diagnostic_color $opt", self.text)
        self.assertIn("$user_cc $diagnostic_color $opt", self.text)

    def test_rust_diagnostics_force_color_under_ninja(self) -> None:
        self.assertIn("RUST_DIAGNOSTIC_COLOR = --color always\n", self.text)
        self.assertIn("RUST_FLAGS = $RUST_DIAGNOSTIC_COLOR --edition=2024", self.text)


class GenNinjaKernelProviderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = generated_ninja_text()
        cls.clear_text = generated_ninja_text(clear_run=True)

    def test_provider_entry_points_are_replaced_by_special_sources(self) -> None:
        self.assertNotIn("build out/OpenXJ380/kernel/main.o:", self.text)
        self.assertNotIn("build out/OpenXJ380/kernel/syscall/syscall.o:", self.text)
        self.assertIn("build out/special/main.o: special_cxx special/main.cpp", self.text)
        self.assertIn("build out/special/syscall.o: special_cxx special/syscall.cpp", self.text)
        self.assertIn("build out/special/module_abi.o: special_cxx special/module_abi.cpp", self.text)

    def test_2d_core_is_kernel_owned_and_shared_with_graphics(self) -> None:
        for name in ("surface", "cpu", "driver", "execution", "platform", "exports"):
            self.assertIn(f"build out/kernel/graphics2d/{name}.o: root_cxx kernel/graphics2d/{name}.cpp", self.text)
            self.assertNotIn(f"build out/kmod/graphics/kernel/graphics2d/{name}.o:", self.text)
        exports = (ROOT / "kernel/graphics2d/exports.cpp").read_text()
        for symbol in ("g2d_fill_rect", "g2d_blit", "g2d_composite", "g2d_surface_create", "g2d_register_driver",
                       "g2d_unregister_driver", "g2d_submit", "g2d_fence_wait", "g2d_cpu_wait_begin", "g2d_service"):
            self.assertIn(f"EXPORT_SYMBOL({symbol});", exports)

    def test_special_sources_do_not_receive_provider_clear_run_macro(self) -> None:
        special_flags = next(line for line in self.text.splitlines() if line.startswith("SPECIAL_CPP_FLAGS ="))
        self.assertNotIn("OPENXJ380CONFIG_CLEAR_RUN", special_flags)
        special_main = (ROOT / "special/main.cpp").read_text(encoding="utf-8")
        self.assertNotIn("openxj380/config.h", special_main)
        self.assertNotIn("OPENXJ380_INPUT_OUTPUT_DISABLED", special_main)
        self.assertNotIn("OPENXJ380_GUI_DISABLED", special_main)

    def test_product_boot_splash_precedes_scheduler_and_graphics_takeover(self) -> None:
        special_main = (ROOT / "special/main.cpp").read_text(encoding="utf-8")
        kernel_main = special_main[special_main.index('extern "C" void KernelMain') :]
        self.assertIn(
            "rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution),",
            kernel_main,
        )
        self.assertIn("const int boot_progress_y = (int)boot_debug::reserved_height(fbc);", kernel_main)
        self.assertIn("boot_progress_y + 7, {0xe6, 0xe6, 0xe6});", kernel_main)
        self.assertIn("draw_boot_progress_logo(*fbc_addr);", kernel_main)
        self.assertIn(
            "rect(*fbc_addr, 0, boot_progress_y, int(fbc_addr->horizontal_resolution) / 10 * 10,",
            kernel_main,
        )
        self.assertLess(kernel_main.index("/ 10 * 10"), kernel_main.index("scheduler_start();"))

    def test_boot_splash_uses_xj380_logo_and_progress_bar(self) -> None:
        special_main = (ROOT / "special/main.cpp").read_text(encoding="utf-8")
        self.assertIn("_binary___graphics_logo_xj380_2_png_start", special_main)
        self.assertIn('"Starting..."', (ROOT / "special/boot_splash.h").read_text(encoding="utf-8"))
        self.assertIn(
            "rect(fbc, 0, debug_top, (int)fbc.horizontal_resolution, (int)fbc.vertical_resolution, {0x0d, 0x13, 0x24});",
            special_main,
        )
        self.assertIn(
            "stbir_resize_uint8(src_rgba, src_w, src_h, 0, scaled, logo_w, logo_h, 0, 4)",
            special_main,
        )
        self.assertIn('graphics/logo/xj380_2.o', self.text)

    def test_clear_run_ps2_irqs_route_to_xj380_handlers(self) -> None:
        provider_keyboard = (ROOT / "OpenXJ380/driver/ps2/keyboard.cpp").read_text(encoding="utf-8")
        provider_mouse = (ROOT / "OpenXJ380/driver/ps2/mouse.cpp").read_text(encoding="utf-8")
        graphics_module = (ROOT / "kmod/graphics/graphics.cpp").read_text(encoding="utf-8")
        self.assertIn("event.route = OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ", provider_keyboard)
        self.assertIn("OpenXJ380Socket_KeyboardInterrupt(&event)", provider_keyboard)
        self.assertIn("event.route = OPENXJ380_INPUT_ROUTE_XJ380_PS2_IRQ", provider_mouse)
        self.assertIn("OpenXJ380Socket_MouseInterrupte(&event)", provider_mouse)
        self.assertIn("c_keyboard_handler(event->regs, event->error_code)", graphics_module)
        self.assertIn("c_mouse_handler(event->regs, event->error_code)", graphics_module)

    def test_graphics_worker_dispatches_keyboard_characters_to_user_windows(self) -> None:
        graphics_module = (ROOT / "kmod/graphics/graphics.cpp").read_text(encoding="utf-8")
        ime_graphics = (ROOT / "graphics/ime.cpp").read_text(encoding="utf-8")
        self.assertIn("graphics_ime_poll();", graphics_module)
        self.assertIn("graphics_ime_dispatch_key(key)", graphics_module)
        self.assertIn("graphics_traced_input_pop(&event)", graphics_module)
        self.assertIn("graphics_input_pop(event)", graphics_module)
        self.assertIn("graphics_ime_filter_wayland_key(window, key)", graphics_module)
        self.assertIn("MSG_CHAR : MSG_SPCHAR", ime_graphics)
        self.assertGreaterEqual(graphics_module.count("graphics_dispatch_input();"), 2)

    def test_product_input_is_initialized_synchronously_before_graphics_worker(self) -> None:
        graphics_module = (ROOT / "kmod/graphics/graphics.cpp").read_text(encoding="utf-8")
        startup = graphics_module[graphics_module.index("static int graphics_start(void *argument)") :]
        self.assertLess(startup.index("fbc_addr = fbc"), startup.index("keyboard_init();"))
        self.assertLess(startup.index("keyboard_init();"), startup.index("mouse_init();"))
        self.assertLess(startup.index("mouse_init();"), startup.index("create_kernel_worker"))

    def test_unhandled_provider_ps2_irqs_drain_i8042(self) -> None:
        provider_keyboard = (ROOT / "OpenXJ380/driver/ps2/keyboard.cpp").read_text(encoding="utf-8")
        provider_mouse = (ROOT / "OpenXJ380/driver/ps2/mouse.cpp").read_text(encoding="utf-8")
        self.assertIn("(void)inb(PORT_KB_DATA);\n        send_eoi();", provider_keyboard)
        self.assertIn("(void)inb(PS2_DATA_PORT);\n        send_eoi();", provider_mouse)

    def test_provider_applications_are_excluded_and_shared_rtld_is_explicit(self) -> None:
        # The portable protocol library is an explicit product input, like the
        # shared loaders; provider applications and its XAPI stay excluded.
        application_graph = self.text.replace("OpenXJ380/user/wayland/server.cpp", "").replace(
            "OpenXJ380/user/wayland/server.h", "").replace("OpenXJ380/user/mountiso.cpp", "").replace(
            "OpenXJ380/user/x11/xwm.cpp", "").replace("OpenXJ380/user/x11/xwm.h", "")
        self.assertNotRegex(application_graph, r"OpenXJ380/user/(?!(?:rtld|epf_rtld)(?:/|\s|$))")
        self.assertIn("build out/wayland/server.o: user_cxx_custom OpenXJ380/user/wayland/server.cpp", self.text)
        self.assertIn("build out/x11/xwm.o: user_cxx_custom OpenXJ380/user/x11/xwm.cpp", self.text)
        x11_link = next(line for line in self.text.splitlines() if line.startswith("build out/x11.elf:"))
        self.assertIn("out/x11/xwm.o", x11_link)
        self.assertIn("user/x11/render_mode.h", next(
            line for line in self.text.splitlines() if line.startswith("build out/x11/main.o:")))
        kernel_link = next(line for line in self.text.splitlines() if line.startswith("build out/kernel.krl:"))
        self.assertNotIn("out/wayland/", kernel_link)
        self.assertNotIn("out/x11/", kernel_link)
        self.assertIn("build out/rtld/rtld.c.o: native_rtld_cc OpenXJ380/user/rtld/rtld.c", self.text)
        self.assertIn("build out/epf_rtld/rtld.c.o: epf_rtld_cc OpenXJ380/user/epf_rtld/rtld.c", self.text)
        self.assertIn("build out/rtld_demo/main.c.o: native_rtld_cc user/rtld_demo/main.c", self.text)
        self.assertIn("build out/init.elf.o: user_cxx_custom user/init.cpp", self.text)
        self.assertIn("build out/init.elf: user_ld", self.text)

    def test_product_graphics_are_isolated_in_graphics_module(self) -> None:
        kernel_link = next(line for line in self.text.splitlines() if line.startswith("build out/kernel.krl:"))
        self.assertNotIn("out/graphics/", kernel_link)
        self.assertNotIn("out/driver/fbdev.o", kernel_link)
        self.assertIn("build out/graphics.sys: kmod_link", self.text)
        self.assertIn("graphics/graphics/window/windowm.o", self.text)
        self.assertIn("graphics/driver/ps2/keyboard.o", self.text)
        self.assertIn("graphics/driver/ps2/mouse.o", self.text)
        self.assertIn(
            "build out/kmod/graphics/graphics/ime/platform.o: graphics_kmod_cxx graphics/ime/platform.cpp",
            self.text,
        )

    def test_product_xapi_is_outside_provider_clear_run(self) -> None:
        kernel_link = next(line for line in self.text.splitlines() if line.startswith("build out/kernel.krl:"))
        self.assertNotIn("out/OpenXJ380/kernel/syscall/xapi/xfile.o", kernel_link)
        self.assertNotIn("out/OpenXJ380/kernel/syscall/xapi/xtui.o", kernel_link)
        self.assertNotIn("out/OpenXJ380/kernel/xapi_stubs.o", kernel_link)
        for source in ("xfile", "xtui", "xinstaller"):
            self.assertIn(f"build out/special/{source}.o: special_cxx special/{source}.cpp", self.text)

    def test_product_xapi_syscalls_are_not_hard_disabled(self) -> None:
        syscall = (ROOT / "special/syscall.cpp").read_text(encoding="utf-8")
        self.assertIn("do_xapi_FileDialog", syscall)
        self.assertIn("do_xapi_FlushTime", syscall)
        self.assertIn("do_xapi_GetTaskList", syscall)
        self.assertIn("do_xapi_KillProcess", syscall)
        self.assertNotIn("case XAPI_POWER_ACTION: regs->rax = (uint64_t)-ENOSYS", syscall)
        self.assertIn("case XAPI_NOTIFY_SEND:", syscall)

    def test_graphics_handles_product_notification_xapi(self) -> None:
        graphics_module = (ROOT / "kmod/graphics/graphics.cpp").read_text(encoding="utf-8")
        self.assertIn("do_xapi_SendAppMessage", graphics_module)
        self.assertIn("do_xapi_SendNotification", graphics_module)
        self.assertIn("do_xapi_SetNotifyPrcor", graphics_module)

    def test_clear_run_macro_is_scoped_to_provider_kernel(self) -> None:
        cpp_flags_default = next(line for line in self.text.splitlines() if line.startswith("CPP_FLAGS ="))
        c_flags_default = next(line for line in self.text.splitlines() if line.startswith("C_FLAGS ="))
        self.assertIn("-DOPENXJ380CONFIG_CLEAR_RUN", cpp_flags_default)
        self.assertIn("-DOPENXJ380CONFIG_CLEAR_RUN", c_flags_default)
        cpp_flags = next(line for line in self.clear_text.splitlines() if line.startswith("CPP_FLAGS ="))
        kmod_flags = next(line for line in self.clear_text.splitlines() if line.startswith("KMOD_CXXFLAGS ="))
        self.assertIn("-DOPENXJ380CONFIG_CLEAR_RUN", cpp_flags)
        self.assertNotIn("OPENXJ380CONFIG_CLEAR_RUN", kmod_flags)
        self.assertIn("graphics/kmod/graphics/graphics.o", self.clear_text)
        self.assertIn("graphics/graphics/window/windowm.o", self.clear_text)
        self.assertIn("graphics/driver/ps2/keyboard.o", self.clear_text)
        self.assertIn("graphics/hankaku.o", self.clear_text)


class TaskManagerPerformanceTests(unittest.TestCase):
    def test_system_stats_abi_is_synced_across_kernel_and_user_headers(self) -> None:
        root_header = (ROOT / "include/syscall/pxapi.h").read_text(encoding="utf-8")
        provider_header = (ROOT / "OpenXJ380/include/syscall/pxapi.h").read_text(encoding="utf-8")
        user_header = (ROOT / "user/xapi/include/libsys.h").read_text(encoding="utf-8")
        for header in (root_header, provider_header, user_header):
            self.assertIn("XAPI_GET_SYSTEM_STATS", header)
            self.assertIn("cpu_total_ticks", header)
            self.assertIn("memory_free_bytes", header)
        self.assertIn("#define XAPI_GET_SYSTEM_STATS          7472", root_header)
        self.assertIn("#define XAPI_GET_SYSTEM_STATS          7472", provider_header)
        self.assertIn("#define XAPI_GET_SYSTEM_STATS  7472", user_header)

    def test_system_stats_dispatch_and_scheduler_counters_are_wired(self) -> None:
        syscall = (ROOT / "special/syscall.cpp").read_text(encoding="utf-8")
        xtui = (ROOT / "special/xtui.cpp").read_text(encoding="utf-8")
        scheduler = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text(encoding="utf-8")
        self.assertIn("case XAPI_GET_SYSTEM_STATS", syscall)
        self.assertIn("do_xapi_GetSystemStats", xtui)
        self.assertIn("__atomic_fetch_add(&system_cpu_total_ticks", scheduler)
        self.assertIn("__atomic_fetch_add(&system_cpu_busy_ticks", scheduler)

    def test_task_manager_has_two_tabs_and_one_minute_sampling_history(self) -> None:
        taskmgr = (ROOT / "user/taskmgr/taskmgr.cpp").read_text(encoding="utf-8")
        self.assertIn("PERFORMANCE_TAB", taskmgr)
        self.assertIn("#define TASKMGR_HISTORY 60", taskmgr)
        self.assertIn("xapi_GetSystemStats(&stats)", taskmgr)
        self.assertIn("stats_tick >= 10", taskmgr)
        self.assertIn("g_have_previous_stats", taskmgr)
        self.assertIn("g_memory_history", taskmgr)

    def test_task_cpu_runtime_is_exported_and_sorted_in_task_manager(self) -> None:
        root_abi = (ROOT / "include/syscall/pxapi.h").read_text(encoding="utf-8")
        provider_abi = (ROOT / "OpenXJ380/include/syscall/pxapi.h").read_text(encoding="utf-8")
        pcb = (ROOT / "OpenXJ380/include/task/pcb.h").read_text(encoding="utf-8")
        scheduler = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text(encoding="utf-8")
        taskmgr = (ROOT / "user/taskmgr/taskmgr.cpp").read_text(encoding="utf-8")
        xtui = (ROOT / "special/xtui.cpp").read_text(encoding="utf-8")
        for source in (root_abi, provider_abi):
            self.assertIn("cpu_runtime_ticks", source)
        self.assertIn("uint64_t runtime_ticks;", pcb)
        self.assertIn("__atomic_fetch_add(&current->runtime_ticks", scheduler)
        self.assertIn("taskmgr_process_runtime_ticks", xtui)
        self.assertIn("g_task_cpu_percent", taskmgr)
        self.assertIn("TASK_SORT_CPU_DESC", taskmgr)
        self.assertIn("TASK_SORT_MEMORY_DESC", taskmgr)
        self.assertIn("draw_usage_bar", taskmgr)
        self.assertIn("COLOR_CPU_FILL", taskmgr)
        self.assertIn("COLOR_MEMORY_FILL", taskmgr)
        self.assertIn('taskmgr_tr("taskmgr.now")', taskmgr)
        self.assertIn('"taskmgr.sorted_by_cpu_usage_descending"', taskmgr)
        self.assertIn('"taskmgr.sorted_by_memory_usage_descending"', taskmgr)

    def test_dock_displays_live_usage_bars_and_network_icons(self) -> None:
        dock = (ROOT / "user/dock/dock.cpp").read_text(encoding="utf-8")
        self.assertIn("xapi_GetSystemStats(&stats)", dock)
        self.assertIn("draw_usage_bar(cpu_x, g_cpu_percent, g_stats_available && g_cpu_percent_valid)", dock)
        self.assertIn("draw_usage_bar(memory_x, g_memory_percent, g_stats_available)", dock)
        self.assertIn("read_network_state", dock)
        self.assertIn('open("/run/NetworkManager/status", O_RDONLY)', dock)
        self.assertIn("dock_network_icon_path(g_network_state)", dock)
        network = (ROOT / "user/dock/dock_network.h").read_text(encoding="utf-8")
        for icon in ("net_full.png", "net_blank.png"):
            self.assertIn(f'"/system/resources/icon/{icon}"', network)
            self.assertTrue((ROOT / "resources" / "icon" / icon).is_file())
        self.assertIn('"/apps/system/netcfg/netcfg.elf"', dock)
        self.assertIn("stats_tick >= 2", dock)
        self.assertIn("xapi_RefreshPartWindow(g_handle, system_stats_x1()", dock)

    def test_snipping_tool_wiring_and_bmp_capture(self) -> None:
        root_header = (ROOT / "include/syscall/pxapi.h").read_text(encoding="utf-8")
        provider_header = (ROOT / "OpenXJ380/include/syscall/pxapi.h").read_text(encoding="utf-8")
        user_header = (ROOT / "user/xapi/include/libsys.h").read_text(encoding="utf-8")
        graphics = (ROOT / "kmod/graphics/graphics.cpp").read_text(encoding="utf-8")
        keyboard = (ROOT / "driver/ps2/keyboard.cpp").read_text(encoding="utf-8")
        snipping = (ROOT / "user/snippingtool/snippingtool.cpp").read_text(encoding="utf-8")
        for header in (root_header, provider_header, user_header):
            self.assertIn("XAPI_CAPTURE_SCREEN", header)
        self.assertIn("case XAPI_CAPTURE_SCREEN", graphics)
        self.assertIn("KeyboardGlobalActionScreenshot", keyboard)
        self.assertIn("KB_USB_S_USAGE", keyboard)
        self.assertIn("snippingtool.elf", keyboard)
        self.assertIn("xapi_CaptureScreen", snipping)
        self.assertIn("xapi_WriteBufferA", snipping)
        self.assertIn("draw_size_label", snipping)
        self.assertIn("xapi_SendNotification", snipping)
        self.assertIn("make_capture_path", snipping)
        self.assertIn("header[0]", snipping)
        self.assertIn("header[1]", snipping)
        self.assertIn('open(path, O_WRONLY | O_CREAT | O_EXCL, 0644)', snipping)
        self.assertIn('"snippingtool/snippingtool.cpp"', (ROOT / "tools/gen_ninja.py").read_text(encoding="utf-8"))
        self.assertIn('"snippingtool"', (ROOT / "tools/ninja_build.py").read_text(encoding="utf-8"))

    def test_fatfs_and_image_failures_do_not_reach_decoder_with_bad_buffers(self) -> None:
        fatfs = (ROOT / "OpenXJ380/driver/fs/fatfs/fatfs.cpp").read_text(encoding="utf-8")
        image = (ROOT / "graphics/image/image.cpp").read_text(encoding="utf-8")
        self.assertIn("if (res != FR_OK)", fatfs)
        self.assertIn("fatfs_open: f_open failed", fatfs)
        self.assertIn("image_decode_guard", image)
        self.assertIn("PrintPicture_blend: read failed", image)
        self.assertIn("LoadPicture: read failed", image)


if __name__ == "__main__":
    unittest.main()
