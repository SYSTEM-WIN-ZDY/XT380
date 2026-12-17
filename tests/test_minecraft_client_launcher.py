# SPDX-License-Identifier: Apache-2.0
"""Run the Java source launcher against isolated GLFW/game boundary fixtures."""
import base64
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'resources/minecraft-client17/Xj380MinecraftClient.java'


class MinecraftClientLauncherTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        java = os.environ.get('MINECRAFT_CLIENT_TEST_JAVA') or shutil.which('java')
        if not java:
            raise unittest.SkipTest('set MINECRAFT_CLIENT_TEST_JAVA to the verified Java 17 launcher')
        cls.java = Path(java).resolve()
        cls.temporary = tempfile.TemporaryDirectory()
        cls.work = Path(cls.temporary.name)
        cls.classes = cls.work / 'classes'
        glfw = cls.work / 'org/lwjgl/glfw/GLFW.java'
        glfw.parent.mkdir(parents=True)
        glfw.write_text('package org.lwjgl.glfw; public class GLFW {\n'
                        ' public static final int GLFW_PLATFORM=0x50003, GLFW_PLATFORM_X11=0x60004;\n'
                        ' public static final int GLFW_PLATFORM_WAYLAND=0x60003;\n'
                        ' public static int selected;\n'
                        ' public static void glfwInitHint(int hint,int value) {\n'
                        '  if(hint!=GLFW_PLATFORM || (value!=GLFW_PLATFORM_X11 && value!=GLFW_PLATFORM_WAYLAND))\n'
                        '   throw new AssertionError();\n'
                        '  selected=value; } }\n')
        game = cls.work / 'net/minecraft/client/main/Main.java'
        game.parent.mkdir(parents=True)
        game.write_text('package net.minecraft.client.main; public class Main {\n'
                        ' public static void main(String[] args) {\n'
                        '  if(org.lwjgl.glfw.GLFW.selected==0) throw new AssertionError("platform");\n'
                        '  System.out.println("FIXTURE_GLFW_PLATFORM="+org.lwjgl.glfw.GLFW.selected);\n'
                        '  for(String arg:args) System.out.println("FIXTURE_ARG="+\n'
                        '   java.util.Base64.getEncoder().encodeToString(arg.getBytes(java.nio.charset.StandardCharsets.UTF_8)));\n'
                        '  System.out.println("FIXTURE_NATIVE="+System.getProperty("jna.tmpdir")); } }\n')
        subprocess.run([str(cls.java.with_name('javac')), '--release', '17', '-d', str(cls.classes),
                        str(glfw), str(game)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def launch(self, home, *arguments, backend=None):
        env = dict(os.environ)
        for key in ['JAVA_TOOL_OPTIONS', 'JDK_JAVA_OPTIONS', 'CLASSPATH', 'LD_PRELOAD', 'LD_LIBRARY_PATH']:
            env.pop(key, None)
        env.pop('MINECRAFT_CLIENT_BACKEND', None)
        if backend is not None:
            env['MINECRAFT_CLIENT_BACKEND'] = backend
        return subprocess.run([str(self.java), '-Duser.home=' + str(home), '-cp', str(self.classes),
                               str(SOURCE), *arguments], capture_output=True, text=True, env=env, timeout=30)

    def profile(self, work):
        path = work / 'private session.properties'
        path.write_text('username=VerifiedPlayer\nuuid=12345678-1234-1234-1234-123456789abc\n'
                        'accessToken=fixture_bearer_secret\nxuid=123456789\nclientId=fixture_client\n')
        path.chmod(0o600)
        return path

    def arguments(self, result):
        self.assertEqual(result.returncode, 0, result.stderr)
        return [base64.b64decode(line.partition('=')[2]).decode() for line in result.stdout.splitlines()
                if line.startswith('FIXTURE_ARG=')]

    def test_demo_plan_does_not_create_game_or_session_state(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            result = self.launch(home, '--demo', '--plan')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('demo=true', result.stdout)
            self.assertNotIn('FIXTURE_ARG=', result.stdout)
            self.assertEqual(list(home.iterdir()), [])

    def test_authenticated_plan_redacts_all_session_values(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            profile = self.profile(home)
            result = self.launch(home, '--plan', '--session-file', str(profile))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('demo=false', result.stdout)
            for secret in ['VerifiedPlayer', 'fixture_bearer_secret', '123456789abc', str(profile)]:
                self.assertNotIn(secret, result.stdout + result.stderr)
            self.assertEqual(list(home.iterdir()), [profile])

    def test_authenticated_arguments_and_x11_hint_reach_original_entry(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            profile = self.profile(home)
            directory = home / 'worlds with spaces $HOME'
            result = self.launch(home, '--session-file', str(profile), '--game-directory', str(directory),
                                 '--quick-play-singleplayer', 'World with spaces $HOME', '--width', '960', '--height', '540')
            args = self.arguments(result)
            self.assertIn('FIXTURE_GLFW_PLATFORM=' + str(0x60004), result.stdout)
            values = dict(zip(args[::2], args[1::2]))
            self.assertEqual(values['--username'], 'VerifiedPlayer')
            self.assertEqual(values['--uuid'], '12345678123412341234123456789abc')
            self.assertEqual(values['--accessToken'], 'fixture_bearer_secret')
            self.assertEqual(values['--userType'], 'msa')
            self.assertEqual(values['--gameDir'], str(directory))
            self.assertEqual(values['--quickPlaySingleplayer'], 'World with spaces $HOME')
            self.assertEqual(values['--width'], '960')
            self.assertEqual(values['--height'], '540')
            self.assertNotIn('--demo', args)
            self.assertEqual((directory / '.xj380/natives').stat().st_mode & 0o777, 0o700)

    def test_demo_is_explicit_and_does_not_supply_a_license_profile(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            args = self.arguments(self.launch(home, '--demo'))
            self.assertIn('--demo', args)
            self.assertNotIn('--uuid', args)
            self.assertNotIn('--xuid', args)
            self.assertEqual(args[args.index('--accessToken') + 1], '')
            self.assertFalse((home / '.config').exists())

    def test_demo_shortcut_supports_double_gui_scale_on_first_launch_and_relaunch(self):
        shortcut = SOURCE.with_name('minecraft-demo17.desktop').read_text().splitlines()
        command, = (line.removeprefix('Exec=') for line in shortcut if line.startswith('Exec='))
        executable, *options = shlex.split(command)
        self.assertEqual(executable, '/usr/bin/minecraft-client17')
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            for _ in range(2):
                args = self.arguments(self.launch(home, *options, backend='wayland'))
                self.assertIn('--demo', args)
                # Auto scale needs at least 320 x 240 logical pixels at each step.
                self.assertEqual(args[args.index('--width') + 1], '854')
                self.assertEqual(args[args.index('--height') + 1], '480')

    def test_first_launch_seeds_the_measured_performance_profile(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            args = self.arguments(self.launch(home, '--demo'))
            self.assertEqual(args[args.index('--width') + 1], '640')
            self.assertEqual(args[args.index('--height') + 1], '480')
            options = home / '.local/share/minecraft/1.20.4/options.txt'
            settings = dict(line.split(':', 1) for line in options.read_text().splitlines())
            self.assertEqual(settings['enableVsync'], 'false')
            self.assertEqual(settings['maxFps'], '260')
            self.assertEqual(settings['renderDistance'], '2')
            self.assertEqual(settings['graphicsMode'], '0')
            self.assertEqual(settings['ao'], 'false')
            self.assertEqual(settings['entityShadows'], 'false')

    def test_first_launch_preserves_existing_game_options(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            directory = home / 'existing game'
            directory.mkdir()
            options = directory / 'options.txt'
            original = 'enableVsync:true\nmaxFps:60\nrenderDistance:12\n'
            options.write_text(original)
            args = self.arguments(self.launch(home, '--demo', '--game-directory', str(directory)))
            self.assertEqual(args[args.index('--width') + 1], '854')
            self.assertEqual(args[args.index('--height') + 1], '480')
            self.assertEqual(options.read_text(), original)

    def test_wayland_default_dimensions_survive_relaunch(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            self.arguments(self.launch(home, '--demo', backend='wayland'))
            options = home / '.local/share/minecraft/1.20.4/options.txt'
            original = options.read_bytes()
            args = self.arguments(self.launch(home, '--demo', backend='wayland'))
            self.assertEqual(args[args.index('--width') + 1], '640')
            self.assertEqual(args[args.index('--height') + 1], '480')
            args = self.arguments(self.launch(home, '--demo', '--width', '960', '--height', '540',
                                              backend='wayland'))
            self.assertEqual(args[args.index('--width') + 1], '960')
            self.assertEqual(args[args.index('--height') + 1], '540')
            self.assertEqual(options.read_bytes(), original)

    def test_wayland_hint_reaches_original_demo_entry(self):
        with tempfile.TemporaryDirectory() as temporary:
            result = self.launch(Path(temporary), '--demo', backend='wayland')
            self.assertIn('--demo', self.arguments(result))
            self.assertIn('platform=wayland', result.stdout)
            self.assertIn('FIXTURE_GLFW_PLATFORM=' + str(0x60003), result.stdout)

    def test_shell_uses_native_home_for_default_game_and_session_paths(self):
        for demo in [True, False]:
            with self.subTest(demo=demo), tempfile.TemporaryDirectory() as temporary:
                home = Path(temporary) / 'native home $HOME'
                home.mkdir()
                if not demo:
                    session = home / '.config/xj380/minecraft/session.properties'
                    session.parent.mkdir(parents=True)
                    self.profile(home).rename(session)
                installed = Path(temporary) / 'installed client'
                installed.mkdir()
                shutil.copy2(SOURCE, installed / SOURCE.name)
                (installed / 'classpath.txt').write_text(str(self.classes) + '\n')
                source = (ROOT / 'resources/minecraft-client17/minecraft-client17').read_text()
                source = source.replace('client_home=/usr/share/minecraft-client/1.20.4',
                                        'client_home=' + shlex.quote(str(installed)))
                source = source.replace('/usr/bin/java17', shlex.quote(str(self.java)))
                launcher = Path(temporary) / 'minecraft-client17'
                launcher.write_text(source)
                env = {**os.environ, 'HOME': str(home), 'DISPLAY': ':101', 'XAUTHORITY': '/private/xauth'}
                for key in ['JAVA_TOOL_OPTIONS', 'JDK_JAVA_OPTIONS', 'CLASSPATH', 'LD_PRELOAD', 'LD_LIBRARY_PATH']:
                    env.pop(key, None)
                result = subprocess.run(['/usr/bin/bash', str(launcher), *(['--demo'] if demo else [])],
                                        capture_output=True, text=True, env=env, timeout=30)
                args = self.arguments(result)
                self.assertEqual(args[args.index('--gameDir') + 1],
                                 str(home / '.local/share/minecraft/1.20.4'))
                if not demo:
                    self.assertEqual(args[args.index('--username') + 1], 'VerifiedPlayer')

    def test_invalid_launch_options_fail_before_creating_game_data(self):
        cases = [('--demo', '--demo'), ('--demo', '--accessToken', 'untrusted'),
                 ('--demo', '--session-file', '/untrusted'), ('--demo', '--game-directory', 'relative'),
                 ('--demo', '--game-directory', '/usr/share/minecraft-client/1.20.4/world'),
                 ('--demo', '--width', '0'), ('--demo', '--height', '99999'),
                 ('--demo', '--width'), ('--demo', '--quick-play-singleplayer', '../world')]
        for arguments in cases:
            with self.subTest(arguments=arguments), tempfile.TemporaryDirectory() as temporary:
                home = Path(temporary)
                result = self.launch(home, *arguments)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertNotIn('FIXTURE_ARG=', result.stdout)
                self.assertEqual(list(home.iterdir()), [])

    def test_session_missing_public_or_malformed_is_not_silently_demoted(self):
        for kind in ['missing', 'public', 'write_only', 'bad_uuid', 'unknown_field']:
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temporary:
                home = Path(temporary)
                profile = self.profile(home)
                if kind == 'missing':
                    profile.unlink()
                elif kind == 'public':
                    profile.chmod(0o644)
                elif kind == 'write_only':
                    profile.chmod(0o200)
                elif kind == 'bad_uuid':
                    profile.write_text(profile.read_text().replace('12345678-1234-1234-1234-123456789abc', 'invalid'))
                else:
                    with profile.open('a') as stream:
                        stream.write('command=untrusted\n')
                result = self.launch(home, '--session-file', str(profile))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertNotIn('demo=true', result.stdout)
                self.assertNotIn('fixture_bearer_secret', result.stdout + result.stderr)
                self.assertFalse((home / '.local').exists())


class MinecraftClientShellTests(unittest.TestCase):
    def home_launch(self, work, home, backend=None, display_environment=None):
        client_home = work / 'installed client'
        client_home.mkdir()
        (client_home / 'classpath.txt').write_text('/original.jar\n')
        fake = work / 'java capture'
        fake.write_text('#!/usr/bin/python3\nimport json,os,sys\nprint(json.dumps(sys.argv[1:]))\n'
                        'print(os.getenv("EGL_PLATFORM", ""), file=sys.stderr)\n')
        fake.chmod(0o755)
        source = (ROOT / 'resources/minecraft-client17/minecraft-client17').read_text()
        source = source.replace('client_home=/usr/share/minecraft-client/1.20.4',
                                'client_home=' + shlex.quote(str(client_home)))
        source = source.replace('/usr/bin/java17', shlex.quote(str(fake)))
        launcher = work / 'minecraft-client17'
        launcher.write_text(source)
        env = {**os.environ, 'DISPLAY': ':101', 'XAUTHORITY': '/private/xauth'}
        env.pop('MINECRAFT_CLIENT_BACKEND', None)
        env.pop('EGL_PLATFORM', None)
        for name in ('WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'XDG_RUNTIME_DIR', 'XDG_SESSION_TYPE'):
            env.pop(name, None)
        if backend is not None:
            env.update(MINECRAFT_CLIENT_BACKEND=backend, WAYLAND_DISPLAY='wayland-0', XDG_RUNTIME_DIR=str(work))
            if backend == 'wayland':
                env.pop('DISPLAY')
                env.pop('XAUTHORITY')
        env.update(display_environment or {})
        if home is None:
            env.pop('HOME', None)
        else:
            env['HOME'] = home
        return subprocess.run(['/usr/bin/bash', str(launcher), '--demo'], env=env,
                              capture_output=True, text=True, timeout=10)

    def test_wayland_shell_launches_with_the_native_egl_platform(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            result = self.home_launch(work, str(work), backend='wayland')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('--demo', json.loads(result.stdout))
            self.assertEqual(result.stderr.strip(), 'wayland')

    def test_desktop_session_selects_wayland_and_honors_x11_override(self):
        cases = [
            (None, {}, 'wayland'),
            (None, {'WAYLAND_DISPLAY': ''}, ''),
            (None, {'XDG_RUNTIME_DIR': ''}, ''),
            (None, {'XDG_SESSION_TYPE': 'x11'}, ''),
            ('x11', {}, ''),
            (None, {'XDG_SESSION_TYPE': '', 'WAYLAND_SOCKET': '3'}, 'wayland'),
        ]
        for backend, overrides, expected in cases:
            with self.subTest(backend=backend, overrides=overrides), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                environment = {'XDG_SESSION_TYPE': 'wayland', 'XDG_RUNTIME_DIR': str(work),
                               'WAYLAND_DISPLAY': 'wayland-0'}
                result = self.home_launch(work, str(work), backend=backend,
                                          display_environment=environment | overrides)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr.strip(), expected)

    def test_native_home_reaches_jvm_as_one_literal_property(self):
        with tempfile.TemporaryDirectory() as temporary:
            home = str(Path(temporary) / 'native home $HOME')
            result = self.home_launch(Path(temporary), home)
            self.assertEqual(result.returncode, 0, result.stderr)
            args = json.loads(result.stdout)
            properties = [arg for arg in args if arg.startswith('-Duser.home=')]
            self.assertEqual(properties, ['-Duser.home=' + home])
            self.assertLess(args.index(properties[0]), args.index('-cp'))
            self.assertEqual(args[-1], '--demo')

    def test_missing_empty_or_relative_native_home_fails_before_java(self):
        for home in [None, '', '.', 'relative/home']:
            with self.subTest(home=home), tempfile.TemporaryDirectory() as temporary:
                result = self.home_launch(Path(temporary), home)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn('HOME must be an absolute path', result.stderr)
                self.assertEqual(result.stdout, '')

    def test_shell_uses_measured_minecraft_heap_defaults_and_honors_overrides(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            client_home = work / 'installed client'
            client_home.mkdir()
            (client_home / 'classpath.txt').write_text('/original jar:/second.jar\n')
            fake = work / 'java capture'
            fake.write_text('#!/usr/bin/python3\nimport json,os,sys\n'
                            'print(json.dumps({"args":sys.argv[1:], "gc":os.getenv("MINECRAFT_CLIENT_GC")}))\n')
            fake.chmod(0o755)
            source = (ROOT / 'resources/minecraft-client17/minecraft-client17').read_text()
            source = source.replace('client_home=/usr/share/minecraft-client/1.20.4',
                                    'client_home=' + shlex.quote(str(client_home)))
            source = source.replace('/usr/bin/java17', shlex.quote(str(fake)))
            launcher = work / 'minecraft-client17'
            launcher.write_text(source)
            env = {**os.environ, 'DISPLAY': ':101', 'XAUTHORITY': '/private/xauth'}
            env.pop('MINECRAFT_CLIENT_GC', None)
            env.pop('MINECRAFT_CLIENT_INITIAL_HEAP', None)
            env.pop('MINECRAFT_CLIENT_MAX_HEAP', None)
            command = ['/usr/bin/bash', str(launcher), '--demo', '--game-directory', '/world with spaces $HOME']
            result = subprocess.run(command, env=env, check=True, capture_output=True, text=True)
            launch = json.loads(result.stdout)
            args = launch['args']
            self.assertEqual(launch['gc'], 'serial')
            self.assertEqual(args[:3], ['-Xms128m', '-Xmx2g', '-XX:+UseCompressedOops'])
            self.assertEqual(args[args.index('-cp') + 1], '/original jar:/second.jar')
            self.assertEqual(args[-3:], ['--demo', '--game-directory', '/world with spaces $HOME'])

            env.update(MINECRAFT_CLIENT_GC='g1', MINECRAFT_CLIENT_INITIAL_HEAP='256m',
                       MINECRAFT_CLIENT_MAX_HEAP='1g')
            result = subprocess.run(command, env=env, check=True, capture_output=True, text=True)
            launch = json.loads(result.stdout)
            self.assertEqual(launch['gc'], 'g1')
            self.assertEqual(launch['args'][:2], ['-Xms256m', '-Xmx1g'])


if __name__ == '__main__':
    unittest.main()
