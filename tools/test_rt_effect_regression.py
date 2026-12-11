#!/usr/bin/env python3
"""CPU-only fault tests for the effect harness, not GPU/backend rendering evidence.

Early-exit tests execute the real shell harness in an owned sandbox. Metric tests execute its unchanged
inline Python against synthetic colored PFMs (all original thresholds, no gate overrides).
"""
from __future__ import annotations
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import numpy as np

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'tools/rt_effect_regression.sh'
OUT: Path
BASE: Path
S2: Path
ROOM_TAIL: Path


def write_pfm(path: Path, rgb: np.ndarray) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix('.new')
    with temporary.open('wb') as stream:
        stream.write(f'PF\n{rgb.shape[1]} {rgb.shape[0]}\n-1.0\n'.encode())
        stream.write(rgb[::-1].astype('<f4').tobytes())  # PFM stores bottom-up rows.
    temporary.replace(path)  # Replace only this owned fixture link, never a reference/asset.


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class HarnessContract(unittest.TestCase):
    def setUp(self) -> None:
        self.d = OUT / self._testMethodName
        self.d.mkdir()
        (self.d / 'tools').mkdir()
        shutil.copy2(HARNESS, self.d / 'tools/rt_effect_regression.sh')
        for name in ['rt_step_parity.py', 'rt_compare_reference.py']:
            (self.d / 'tools' / name).symlink_to(ROOT / 'tools' / name)
        refs = self.d / 'captures/pt_reference'
        refs.mkdir(parents=True)
        names = ['sponza_cloister_ref8192.pfm', 'emitter_room_ref1024.pfm', 'multilight_ref512.pfm',
                 'emitter_room_ref4b_1024.pfm', 'sponza_dark_corridor_ref1024.pfm', 'sponza_balcony_ref1024.pfm']
        self.refs = [refs / n for n in names]
        for p in self.refs:
            os.link(BASE, p)
        (refs / 'sponza_mirror_asset.marker').write_text('synthetic test fixture, not an asset identity\n')
        self.env = {k:v for k,v in os.environ.items() if not k.startswith(('REF_', 'STEP2_'))
                    and k not in ['RUN_DIR', 'RUN_ID', 'DEMO_OVERRIDE']}
        (self.d / 'run.txt').write_text('CPU-only harness contract test: ' + self._testMethodName + '\n')
        (self.d / 'captures.txt').write_text('Synthetic 1920x1080 colored PFMs; no camera/GPU/sample claim. References are owned fixture files.\n')

    def shell(self, behavior: str, **env: str) -> subprocess.CompletedProcess:
        fake = self.d / 'fake-demo'
        fake.write_text('#!/bin/bash\n' + behavior + '\n')
        fake.chmod(0o755)
        e = dict(self.env, DEMO_OVERRIDE=str(fake), RUN_DIR=str(self.d / 'harness'), **env)
        command = ['bash', 'tools/rt_effect_regression.sh', '--no-build']
        r = subprocess.run(command, cwd=self.d, env=e, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
        (self.d / 'console.log').write_text(r.stdout)
        (self.d / 'metrics.json').write_text(json.dumps({'scope':'CPU-only','exit':r.returncode,'command':command},indent=2)+'\n')
        return r

    def triplet(self) -> dict:
        d = self.d / 'harness'
        for n in ['run.txt','captures.txt','metrics.json']:
            self.assertTrue((d/n).is_file(), n)
        return json.loads((d/'metrics.json').read_text())

    def test_missing_reference_triplet(self) -> None:
        r = self.shell('exit 0', REF_DARK_OVERRIDE=str(self.d/'absent.pfm'))
        self.assertEqual(r.returncode, 1)
        m = self.triplet()
        self.assertEqual(m['status'], 'FAIL')
        self.assertEqual(m['phase'], 'reference-preflight')
        self.assertEqual(len(list((self.d/'harness/frames').glob('*.pfm'))), 0)
        self.assertIn('missing reference', m['error'])
        self.assertIn('VERDICT: FAIL', r.stdout)

    def test_zero_exit_without_frame(self) -> None:
        r = self.shell('exit 0')
        self.assertEqual(r.returncode, 2)
        m = self.triplet()
        self.assertEqual(m['phase'], 'capture:sponza_s8')
        self.assertIn('fresh frame required', m['error'])
        self.assertFalse((self.d/'harness/frames/sponza_s8.pfm').exists())

    def test_nonzero_even_with_frame(self) -> None:
        behavior = 'for arg in "$@"; do case "$arg" in --dump-frame-hdr=*) dest="${arg#*=}";; esac; done\n'
        behavior += f'cp "{BASE}" "$dest"\nexit 37'
        r = self.shell(behavior)
        self.assertEqual(r.returncode, 2)
        m = self.triplet()
        self.assertIn('app_exit=37', m['error'])
        p = self.d/'harness/failures/sponza_s8.pfm'
        self.assertEqual(digest(p), digest(BASE))

    def test_existing_run_not_overwritten(self) -> None:
        d = self.d/'harness'; d.mkdir(); sentinel=d/'run.txt';sentinel.write_text('preserved previous evidence\n')
        before=digest(sentinel)
        r=self.shell('exit 0')
        self.assertNotEqual(r.returncode,0)
        self.assertEqual(digest(sentinel),before)
        self.assertIn('RUN_DIR must be new',r.stdout)

    def metric(self, variant: str) -> tuple[dict, Path]:
        d=self.d/'harness';frames=d/'frames';frames.mkdir(parents=True);(d/'failures').mkdir()
        names=['sponza_s8','sponza_s2','sponza_s3','room_s4','room_s8','room_s8ns','lit_s8','view_dark','view_balcony']
        for name in names:
            os.link(S2 if name=='sponza_s2' else BASE,frames/(name+'.pfm'))
        if variant=='step2':
            (frames/'sponza_s2.pfm').unlink();os.link(BASE,frames/'sponza_s2.pfm')
        elif variant=='tail':
            (frames/'room_s8.pfm').unlink();os.link(ROOM_TAIL,frames/'room_s8.pfm')
        elif variant == 'nonfinite':
            source=np.broadcast_to(np.array([.05,.04,.03],dtype='f4'),(1080,1920,3)).copy()
            source[0,0,0]=np.nan
            write_pfm(frames/'sponza_s8.pfm',source)
        elif variant == 'reference_shape':
            write_pfm(self.refs[4],np.ones((2,3,3),dtype='f4'))
        elif variant in ['canonical','multilight','mirror','view']:
            source=np.broadcast_to(np.array([.05,.04,.03],dtype='f4'),(1080,1920,3)).copy()
            name={'canonical':'sponza_s8','multilight':'lit_s8','mirror':'sponza_s8','view':'view_balcony'}[variant]
            if variant=='mirror':source[230:420,1000:1500]*=2
            else:source*=4 if variant=='multilight' else .05 if variant=='canonical' else 2
            write_pfm(frames/(name+'.pfm'),source)
        script=HARNESS.read_text(encoding='utf-8')
        prefix=script.index('python3 - "$OUT" "$REF_SPONZA"')
        body=script[script.index("<<'PY'\n",prefix)+len("<<'PY'\n"):].split('\nPY\n',1)[0]
        # Match the production argv order exactly; no mocked gate function or widened threshold.
        status=d/'regression_status.txt'
        args=[sys.executable,'-',str(frames),*[str(p) for p in self.refs[:4]],str(status),
              str(self.refs[4]),str(self.refs[5]),str(d)]
        r=subprocess.run(args,input=body,cwd=self.d,env=self.env,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
        (self.d/'console.log').write_text(r.stdout)
        if variant in ['nonfinite','reference_shape']:
            self.assertNotEqual(r.returncode,0,r.stdout)
            self.assertIn('invalid image/reference',r.stdout)
            result={'status':'EXPECTED_INPUT_REJECTION','metric_stage_exit':r.returncode,'scope':'CPU-only'}
            (self.d/'metrics.json').write_text(json.dumps(result,indent=2)+'\n')
            return result,d
        self.assertEqual(r.returncode,0,r.stdout)
        m=json.loads((d/'metrics.json').read_text())
        (self.d/'metrics.json').write_text(json.dumps({'scope':'CPU-only inline metric-stage test','status':m['status'],'rows':m['rows'],'failed':m['failed']},indent=2)+'\n')
        return m,d

    def test_all_metric_rows_serialized(self) -> None:
        m,_=self.metric('pass')
        self.assertEqual(m['status'],'PASS')
        self.assertEqual(len(m['rows']),12)
        self.assertEqual(len({r['row'] for r in m['rows']}),12)

    def failing(self,variant: str,label: str,images: list[str]) -> None:
        m,d=self.metric(variant)
        self.assertEqual(m['status'],'FAIL')
        self.assertIn(label,m['failed'])
        for name in images:
            self.assertEqual(digest(d/'failures'/name),digest(d/'frames'/name))

    def test_canonical_failure_frame(self) -> None:
        self.failing('canonical','Sponza Step 8 (canonical)',['sponza_s8.pfm'])

    def test_step2_failure_pair(self) -> None:
        self.failing('step2','Step 2 carve-out guard',['sponza_s2.pfm','sponza_s3.pfm'])

    def test_multilight_failure_frame(self) -> None:
        self.failing('multilight','128 static lights Step 8',['lit_s8.pfm'])

    def test_mirror_region_failure_frame(self) -> None:
        self.failing('mirror','Step 8 region budget',['sponza_s8.pfm'])
        m=json.loads((self.d/'harness/metrics.json').read_text());self.assertIn('Mirror ROI',m['failed'])

    def test_tail_failure_pair(self) -> None:
        self.failing('tail','SHaRC tail diagnostic',['room_s8.pfm','room_s8ns.pfm'])

    def test_fixed_view_failure_frame(self) -> None:
        self.failing('view','Sponza balcony (top-down)',['view_balcony.pfm'])

    def test_nonfinite_input_rejected(self) -> None:
        self.metric('nonfinite')

    def test_reference_resolution_rejected(self) -> None:
        self.metric('reference_shape')


def main() -> int:
    global ROOT,HARNESS,OUT,BASE,S2,ROOM_TAIL
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root',type=Path,default=ROOT)
    parser.add_argument('--harness',type=Path)
    parser.add_argument('--out',type=Path,help='fresh directory to retain CPU fixture evidence')
    args=parser.parse_args();ROOT=args.root.resolve();HARNESS=(args.harness or ROOT/'tools/rt_effect_regression.sh').resolve()
    owner=None
    if args.out:
        OUT=args.out.resolve();OUT.mkdir(parents=True)
    else:
        owner=tempfile.TemporaryDirectory(prefix='rt_effect_contract_');OUT=Path(owner.name)
    # The metric helper is the existing display transform; only synthetic values are generated here.
    sys.path.insert(0,str(ROOT/'tools'))
    from rt_compare_reference import engine_display,luma
    color=np.array([.05,.04,.03],dtype='f4');reference=float(luma(engine_display(color)))
    def scaled_for_ratio(ratio:float) -> np.ndarray:
        lo,hi=1.,4.
        for _ in range(40):
            mid=(lo+hi)/2
            if float(luma(engine_display(color*mid)))/reference<ratio:lo=mid
            else:hi=mid
        return color*((lo+hi)/2)
    BASE=OUT/'base-fixture.pfm';S2=OUT/'step2-fixture.pfm';ROOM_TAIL=OUT/'tail-fixture.pfm'
    for p,c in [(BASE,color),(S2,scaled_for_ratio(1.145)),(ROOM_TAIL,scaled_for_ratio(1.06))]:
        write_pfm(p,np.broadcast_to(c,(1080,1920,3)))
    suite=unittest.defaultTestLoader.loadTestsFromTestCase(HarnessContract)
    result=unittest.TextTestRunner(verbosity=2).run(suite)
    summary={'scope':'CPU-only synthetic harness contract tests; not Metal/Vulkan/D3D12 runtime','tests':result.testsRun,
             'failures':len(result.failures),'errors':len(result.errors),'status':'PASS' if result.wasSuccessful() else 'FAIL'}
    (OUT/'metrics.json').write_text(json.dumps(summary,indent=2)+'\n')
    (OUT/'run.txt').write_text(' '.join(sys.argv)+'\n')
    (OUT/'captures.txt').write_text('CPU-only synthetic 1920x1080 fixture values, no camera/spp/backend rendering claim.\n')
    print(json.dumps(summary))
    if owner:owner.cleanup()
    return 0 if result.wasSuccessful() else 1

if __name__=='__main__':raise SystemExit(main())
