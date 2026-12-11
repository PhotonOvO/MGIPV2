#!/usr/bin/env python3
"""CPU-only switch-analysis contracts; generated arrays are not backend evidence."""
from pathlib import Path
import argparse,importlib.util,json,sys,tempfile,unittest
import numpy as np
P=argparse.ArgumentParser();P.add_argument('--tool',type=Path,required=True);P.add_argument('--root',type=Path,default=Path.cwd());P.add_argument('--out',type=Path,required=True);A=P.parse_args();A.out.mkdir(parents=True,exist_ok=False)
sys.path.insert(0,str(A.root.resolve()/'tools'));spec=importlib.util.spec_from_file_location('switch_test_module',A.tool);mod=importlib.util.module_from_spec(spec);spec.loader.exec_module(mod)
class Contract(unittest.TestCase):
 def setUp(self):
  self.d=A.out/self.id().rsplit('.',1)[-1];self.d.mkdir();rng=np.random.default_rng(8);self.img=rng.uniform(.2,.4,(48,64,3)).astype('f4')
 def write(self,frame,img):
  p=self.d/f'frame_{frame:05d}.pfm'
  with p.open('wb') as f:f.write(f'PF\n{img.shape[1]} {img.shape[0]}\n-1.0\n'.encode());f.write(img[::-1].astype('<f4').tobytes())
  return p
 def frames(self):
  return [self.write(i,self.img*(1.5 if 42<=i<102 or i>=162 else 1)) for i in range(10,220)]
 def test_true_large_shift_not_false_zero(self):
  a=np.random.default_rng(2).uniform(size=(128,160)).astype('f4');b=np.roll(a,24,axis=1);dy,dx,_=mod.contour_shift(a,b);self.assertEqual((dy,dx),(0.,-24.))
 def test_absolute_ids_positive(self):
  r=mod.analyse(self.frames(),[40,100,160],20,10);self.assertEqual(r['status'],'PASS');self.assertEqual([x['first_changed_frame'] for x in r['switches']],[42,102,162]);self.assertTrue(all(x['recovery_frames']==1 for x in r['switches']))
 def test_png_display_domain(self):
  from PIL import Image
  f=[]
  for i in range(10,220):
   p=self.d/f'frame_{i:05d}.png';im=self.img*(1.5 if 42<=i<102 or i>=162 else 1)
   Image.fromarray(np.rint(im*255).astype('uint8')).save(p);f.append(p)
  self.assertEqual(mod.analyse(f,[40,100,160],20,10)['status'],'PASS')
 def test_gap_rejected(self):
  f=self.frames();f.pop(40)
  with self.assertRaisesRegex(ValueError,'contiguous'):mod.analyse(f,[40,100,160],20,10)
 def test_duplicate_rejected(self):
  f=self.frames();f[40]=f[39]
  with self.assertRaisesRegex(ValueError,'contiguous'):mod.analyse(f,[40,100,160],20,10)
 def test_missing_onset_fails(self):
  f=[self.write(i,self.img) for i in range(10,220)];r=mod.analyse(f,[40,100,160],20,10);self.assertEqual(r['status'],'FAIL');self.assertTrue(all(not x['checks']['onset'] for x in r['switches']))
 def test_short_post_rejected(self):
  with self.assertRaisesRegex(ValueError,'isolated'):mod.analyse(self.frames()[:170],[40,100,160],20,10)
 def test_nonfinite_rejected(self):
  f=self.frames();im=self.img.copy();im[0,0,0]=np.nan;self.write(80,im)
  with self.assertRaisesRegex(ValueError,'nonfinite'):mod.analyse(f,[40,100,160],20,10)
 def test_resize_requires_segmentation(self):
  f=self.frames();self.write(80,self.img[:24])
  with self.assertRaisesRegex(ValueError,'incompatible'):mod.analyse(f,[40,100,160],20,10)
 def test_large_geometry_displacement_fails(self):
  f=self.frames()
  for i in range(42,100):self.write(i,np.roll(self.img,10,axis=1)*1.5)
  r=mod.analyse(f,[40,100,160],20,10);self.assertFalse(r['switches'][0]['checks']['contour']);self.assertEqual(r['status'],'FAIL')
  for i in range(42,100):self.write(i,np.roll(np.roll(self.img,1,axis=0),1,axis=1)*1.5)
  r=mod.analyse(f,[40,100,160],20,10);self.assertFalse(r['switches'][0]['checks']['contour'])
suite=unittest.defaultTestLoader.loadTestsFromTestCase(Contract);result=unittest.TextTestRunner(verbosity=2).run(suite)
m={'scope':'CPU-only synthetic analysis contracts, not Metal runtime','tests':result.testsRun,'failures':len(result.failures),'errors':len(result.errors),'status':'PASS' if result.wasSuccessful() else 'FAIL'};(A.out/'metrics.json').write_text(json.dumps(m,indent=2)+'\n');print(json.dumps(m));sys.exit(0 if result.wasSuccessful() else 1)
