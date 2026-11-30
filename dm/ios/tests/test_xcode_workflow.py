"""Exercise the preparation pipeline with synthetic inputs, and stage tiny resources."""
from contextlib import ExitStack, redirect_stdout
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[3]
for folder in ('scripts', 'dm/games', 'dm/tools', 'dm/ios/tools'):
    sys.path.insert(0, str(REPO / folder))
import build_ipa_from_nsp as build
import game
import gen_resources
import nacp
import profile_guess
import sim_metal
import xcode_projects


class XcodePipelineTests(unittest.TestCase):
    def test_prepare_preserves_upstream_options_and_graphics_paths(self):
        for graphics in ('nvn', 'vulkan', 'gl'):
            for derived in (False, True):
                with self.subTest(graphics=graphics, derived=derived):
                    self.prepare_fixture(graphics, derived)

    def prepare_fixture(self, graphics, derived):
        with tempfile.TemporaryDirectory() as temporary, ExitStack() as stack:
            root = Path(temporary).resolve()
            (root / 'prod.keys').touch()
            base = root / 'base.nsp'
            update = root / 'update.nsp'
            base.touch()
            update.touch()
            registered = game.load('0100A6301214E000')
            profile = SimpleNamespace(id=registered.id, title_id=registered.title_id, dir=root / 'profile' / registered.id,
                                      get=registered.get, words=registered.words,
                                      builds=lambda: {'v0': {'display': '1.0.0', 'main': 'other-build'}})
            sources = {key: (False, '') for key in ('glslc_capture', 'vk_capture', 'gl_capture', 'ue_decode', 'oodle_packs', 'ue_legacy')}
            sources['graphics'] = (graphics, 'fixture')
            fam = {'base': base, 'updates': [] if derived else [(327680, update)], 'dlc': []}
            version = 'v0' if derived else 'v327680'
            extraction = root / 'extracted' / version
            (extraction / 'RomFS').mkdir(parents=True)
            (extraction / 'ExeFS').mkdir()
            mocks = {}
            for name, value in {
                'scan_nsps': (int(registered.id, 16), fam), 'check_prereqs': None,
                'free_gb': 10000, 'build_nx_extract': root / 'nx_extract',
                'extract': extraction, 'can_clone': False, 'build_mismatch': [],
                'extract_aoc': None, 'rewrite': None, 'split_shaders': 'fixture-key',
                'build_shaders': root / 'shaders', 'build_vk_shaders': root / 'shaders',
                'build_gl_shaders': root / 'shaders', 'provisional_prep': None, 'chain_header': None,
                'refine_after_rewrite': profile, 'derive_profile': '1.0.0', 'run': None,
            }.items():
                mocks[name] = stack.enter_context(patch.object(build, name, return_value=value))
            stack.enter_context(patch.dict(os.environ))  # derived profiles change the tool search environment
            stack.enter_context(patch.object(game, 'by_title', return_value=registered))
            stack.enter_context(patch.object(game, 'load', return_value=profile))
            stack.enter_context(patch.object(profile_guess, 'build_sources', return_value=sources))
            stack.enter_context(patch.object(nacp, 'name', return_value='Fixture Game'))
            stack.enter_context(patch.object(nacp, 'version', return_value='1.0.0'))
            stack.enter_context(patch.object(nacp, 'languages', return_value=['en-US', 'ja']))
            stack.enter_context(patch.object(xcode_projects, 'signing_settings', return_value={
                'PRODUCT_BUNDLE_IDENTIFIER': 'com.example.saved', 'DEVELOPMENT_TEAM': 'ABCDEFGHIJ'}))
            register = stack.enter_context(patch.object(xcode_projects, 'register_project'))
            progress = build.Progress()
            stack.enter_context(patch.object(build, 'PROG', progress))
            output = io.StringIO()
            try:
                with redirect_stdout(output):
                    code = build.cli([str(root), '-k', str(root / 'prod.keys'), '--prepare-xcode',
                                      '--language', 'ja', '--no-show-fps', '--progress', 'json'])
            finally:
                progress.close()
            self.assertEqual(code, 0)
            events = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertTrue(any(event.get('name') == 'prepare Xcode' for event in events))
            self.assertFalse(any(event.get('name') == 'app build' for event in events))
            command = mocks['run'].call_args.args[0]
            self.assertEqual(command[-1], '--prepare-xcode')
            environment = mocks['run'].call_args.kwargs['env']
            self.assertEqual(environment['DM_LANG'], 'ja')
            self.assertEqual(environment['DM_SHOW_FPS'], '0')
            self.assertEqual(environment['GFXAPI'], graphics)
            self.assertEqual(environment['DM_BUNDLE_ID'], 'com.example.saved')
            self.assertEqual(environment['DM_TEAM_ID'], 'ABCDEFGHIJ')
            self.assertEqual(Path(environment['DM_XCODE_PROJECT_DIR']), root / f'{registered.id}_build/xcode')
            register.assert_called_once()
            self.assertEqual(mocks['derive_profile'].call_count, int(derived))
            if graphics == 'nvn':
                self.assertEqual(Path(environment['MSL_MAC']), root / f'{registered.id}_build/shader/cache')
                self.assertEqual(mocks['split_shaders'].call_args.args[8], derived)
            else:
                builder = mocks['build_vk_shaders' if graphics == 'vulkan' else 'build_gl_shaders']
                self.assertEqual(builder.call_args.kwargs['reuse'], not derived)
            warnings = [event.get('msg', '') for event in events]
            self.assertEqual(any('this Xcode project uses' in message for message in warnings), derived)
            if derived:
                self.assertTrue(any('main is a build' in message for message in warnings))

    def test_provisional_warning_stays_json(self):
        output = io.StringIO()
        profile = SimpleNamespace(dir=Path('/external/profile/fixture'), id='fixture')
        with patch.object(build, 'PROG', build.Progress('json')), redirect_stdout(output):
            build.report_profile_status(profile, profile, 'v0', False, True, 'Xcode project')
        events = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertIn('Xcode project was built from a provisional', events[0]['msg'])


class ResourceStagingTests(unittest.TestCase):
    def test_nvn_vulkan_gl_and_incremental_cleanup(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve() / "Game's $ literal `ticks`"
            ios, romfs, shaders, aoc = [root / name for name in ('xcode', 'romfs', 'shaders', 'aoc')]
            for folder in (ios / 'Gen', romfs, aoc / '1'):
                folder.mkdir(parents=True)
            (ios / 'Gen/dm.xcconfig').touch()
            (romfs / 'marker').write_text('game')
            (aoc / '1/content').write_text('dlc')
            chain_h = root / 'dmsh_chain.h'
            chain_h.write_text('#define DMSH_CHAIN "fixture"\n')
            app = root / 'products/DmIOS.app'
            environment = dict(os.environ, SRCROOT=str(ios), TARGET_BUILD_DIR=str(app.parent),
                               UNLOCALIZED_RESOURCES_FOLDER_PATH=app.name, PLATFORM_NAME='iphoneos')
            for chain in ('b-fixture', 'vk', 'gl'):
                with self.subTest(chain=chain):
                    shader = shaders / chain
                    shader.mkdir(parents=True)
                    (shader / 'fixture.metallib').write_text(chain)
                    arguments = ['gen_resources.py', str(ios), str(romfs), 'marker', str(shader), chain, str(aoc), str(root / 'dd'), str(chain_h)]
                    with patch.object(sys, 'argv', arguments):
                        gen_resources.main()
                    result = subprocess.run(['bash', str(REPO / 'dm/ios/tools/stage_resources.sh')],
                                            env=environment, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual((app / 'romfs/marker').read_text(), 'game')
                    self.assertEqual((app / 'msl' / chain / 'fixture.metallib').read_text(), chain)
                    self.assertEqual([p.name for p in (app / 'msl').iterdir()], [chain])
                    self.assertEqual((app / 'aoc/1/content').read_text(), 'dlc')
            # OpenGL and Vulkan device libraries cannot be staged as simulator shaders.
            result = subprocess.run(['bash', str(REPO / 'dm/ios/tools/stage_resources.sh')],
                                    env=dict(environment, PLATFORM_NAME='iphonesimulator'), capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('offline NVN shaders only', result.stderr)
            # Sources moved to another shader chain since preparing: stop before copying anything.
            arguments = ['gen_resources.py', str(ios), str(romfs), 'marker', str(shaders / 'b-fixture'), 'b-fixture', str(aoc), str(root / 'dd'), str(chain_h)]
            with patch.object(sys, 'argv', arguments):
                gen_resources.main()
            chain_h.write_text('#define DMSH_CHAIN "newer"\n')
            result = subprocess.run(['bash', str(REPO / 'dm/ios/tools/stage_resources.sh')],
                                    env=environment, capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('prepare the game again', result.stderr)
            self.assertEqual([p.name for p in (app / 'msl').iterdir()], ['gl'])
            # A disconnected drive fails before deleting the last good app's resources.
            (romfs / 'marker').unlink()
            result = subprocess.run(['bash', str(REPO / 'dm/ios/tools/stage_resources.sh')],
                                    env=environment, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertTrue((app / 'romfs/marker').exists())
            self.assertTrue((app / 'msl/gl/fixture.metallib').exists())
            # Unsigned IPA mode bypasses staging even without a device or mounted data.
            environment.update(DM_COPY_GAME_RESOURCES='NO', PLATFORM_NAME='iphonesimulator')
            result = subprocess.run(['bash', str(REPO / 'dm/ios/tools/stage_resources.sh')], env=environment)
            self.assertEqual(result.returncode, 0)


class SimulatorShaderInputsTests(unittest.TestCase):
    def test_requires_matching_inputs_and_sources(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            mac, device, output = [root / folder / 'b-fixture' for folder in ('cache', 'ios', 'simulator')]
            for directory in (mac, device):
                directory.mkdir(parents=True)
                (directory / 'inputs.tsv').write_text('game\tfixture\ninputs\tdigest\n')
                (directory / 'sample_b.json').write_text(json.dumps(
                    {'chain': 'fixture', 'key': 'sample_b', 'bindings': [], 'chain_metal': directory.parent.name}))
            source = mac / 'sample_b.metal'
            source.write_text('kernel void sample() {}')
            (device / 'sample_b.metallib').touch()
            (device / 'sample_bf.metallib').touch()  # Optional tile variant has no standalone source.
            libs, _ = sim_metal.shader_inputs(mac, device, output)
            self.assertEqual([lib.name for lib in libs], ['sample_b.metallib'])
            self.assertRaises(ValueError, sim_metal.shader_inputs, mac, device, device)
            source.unlink()
            self.assertRaisesRegex(ValueError, 'Missing MSL', sim_metal.shader_inputs, mac, device, output)
            source.write_text('kernel void sample() {}')
            (device / 'inputs.tsv').write_text('game\tfixture\ninputs\tother\n')
            self.assertRaisesRegex(ValueError, 'inputs differ', sim_metal.shader_inputs, mac, device, output)

    def test_fixed_slot_direct_entries_keep_original_binding_identity(self):
        source = '''struct Params { float4 color; };
struct spvDescriptorSetBuffer0
{
    constant Params* fp_c3 [[id(2)]];
    texture2d<float> fp_t [[id(4)]];
    sampler fp_tSmplr [[id(7)]];
};
fragment float4 main0(constant spvDescriptorSetBuffer0& spvDescriptorSet0 [[buffer(0)]])
{
    return spvDescriptorSet0.fp_c3->color *
           spvDescriptorSet0.fp_t.sample(spvDescriptorSet0.fp_tSmplr, float2(0.5));
}
'''
        reflection = {'route': 'B', 'stage': 'ps', 'entry': 'main0', 'bindings': [
            {'kind': 'cbuf', 'arg_id': 2, 'msl_name': 'fp_c3', 'msl_type': 'constant Params*'},
            {'kind': 'tex', 'arg_id': 4, 'msl_name': 'fp_t', 'msl_type': 'texture2d<float>'},
            {'kind': 'samp_tex', 'arg_id': 7, 'msl_name': 'fp_tSmplr', 'msl_type': 'sampler'},
        ]}
        result = sim_metal.direct_binding_source(source, reflection)
        self.assertTrue(result.startswith(source))
        variant = result[len(source):]
        self.assertIn('main0_sim_direct(', variant)
        self.assertIn('constant Params* dm_sim_arg_2 [[buffer(2)]]', variant)
        self.assertIn('texture2d<float> dm_sim_arg_4 [[texture(4)]]', variant)
        self.assertIn('sampler dm_sim_arg_7 [[sampler(7)]]', variant)
        self.assertIn('dm_sim_arg_4.sample(dm_sim_arg_7', variant)
        self.assertNotIn('spvDescriptorSet0', variant)
        # Reject layouts that cannot be reproduced by fixed Metal bindings.
        unsupported = dict(reflection, bindings=[dict(b, kind='img') if b['arg_id'] == 4 else b
                                                 for b in reflection['bindings']])
        self.assertIsNone(sim_metal.direct_binding_source(source, unsupported))
        self.assertIsNone(sim_metal.direct_binding_source(
            source.replace('[[id(4)]]', '[[id(5)]]'), reflection))
        self.assertIsNone(sim_metal.direct_binding_source(
            source.replace('spvDescriptorSet0.fp_c3->color', 'helper(spvDescriptorSet0)'), reflection))


if __name__ == '__main__':
    unittest.main()
