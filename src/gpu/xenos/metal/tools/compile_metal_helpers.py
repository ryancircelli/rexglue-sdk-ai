"""Compile XeniOS's built-in Metal helpers using its shader_cc MSL arguments.

Adapted from Fable II Recomp for macOS (MIT), tools/compile_metal_helpers.py.
Usage: compile_metal_helpers.py <xenios-source dir> <generated dir> [jobs]
Writes <generated>/rex/{graphics,ui}/shaders/bytecode/metal/<name>.h.
"""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import tempfile

import sys
xenios_root=Path(sys.argv[1]).resolve()
root=Path(sys.argv[2]).resolve()
max_jobs=int(sys.argv[3]) if len(sys.argv)>3 else 4
target_platform=sys.argv[4] if len(sys.argv)>4 else 'macos'
if target_platform=='ios-sim':
  metal_target_flags=['-target','air64-apple-ios17.0-simulator','-std=ios-metal2.3']
elif target_platform=='ios':
  metal_target_flags=['-std=ios-metal2.3','-mios-version-min=17.0']
else:
  metal_target_flags=['-std=macos-metal2.3','-mmacosx-version-min=15.0']
# Xcode 27's default wrapper may ignore the installed asset toolchain.
component=json.loads(subprocess.check_output(['xcodebuild','-showComponent','MetalToolchain','-json'],text=True))
metal_bin=Path(component['toolchainSearchPath'])/'Metal.xctoolchain/usr/bin'
xenia=xenios_root/'src/xenia'

def build_vfs_overlay():
 src=xenia/'gpu/shaders/resolve.xesli'
 orig=src.read_text()
 a1='    uint dest_format;\n    float dest_exp_bias_factor;'
 r1='    uint dest_format;\n    uint dest_number;\n    float dest_exp_bias_factor;'
 a2=(
     '    resolve_info.dest_exp_bias_factor = int_bits_to_float_xe(\n'
     '        (int(dest_info) << (32 - (16 + 6)) >> (32 - 6) << 23) +\n'
     '        float_bits_to_int_xe(1.0f));'
 )
 r2=a2+(
     '\n    // Unsigned-integer 16-bit destinations (copy_dest_number == 2) store\n'
     '    // integer units; the UNorm packers multiply by 65535, so pre-divide.\n'
     '    resolve_info.dest_number = (dest_info >> 13u) & 7u;\n'
     '    if (resolve_info.dest_number == 2u &&\n'
     '        (resolve_info.dest_format == kXenosFormat_16 ||\n'
     '         resolve_info.dest_format == kXenosFormat_16_16 ||\n'
     '         resolve_info.dest_format == kXenosFormat_16_16_16_16)) {\n'
     '      resolve_info.dest_exp_bias_factor *= 1.0f / 65535.0f;\n'
     '    }'
 )
 if a1 not in orig or a2 not in orig:
  raise RuntimeError(f'Unexpected resolve.xesli layout in {src}')
 patched=orig.replace(a1,r1,1).replace(a2,r2,1)
 vfs_dir=root/'vfs'
 vfs_dir.mkdir(parents=True,exist_ok=True)
 ov_file=vfs_dir/'resolve.xesli'
 if not ov_file.exists() or ov_file.read_text()!=patched:
  ov_file.write_text(patched)

 # Fix DXT3A_AS_1_1_1_1 component bit order (red in bit 0, alpha in bit 3) in
 # pinned xenios pixel_formats.xesli (matches xenia-canary / rexglue c760562e6f).
 pf_src=xenia/'gpu/shaders/pixel_formats.xesli'
 pf_orig=pf_src.read_text()
 bgra_old=(
     '  uint4_xe row =\n'
     '      (((halfblocks.xxyy >> uint2_xe(3u, 11u).xyxy) & 1u) << 8u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(7u, 15u).xyxy) & 1u) << 24u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(2u, 10u).xyxy) & 1u) << 4u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(6u, 14u).xyxy) & 1u) << 20u) |\n'
     '      ((halfblocks.xxyy >> uint2_xe(1u, 9u).xyxy) & 1u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(5u, 13u).xyxy) & 1u) << 16u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(0u, 8u).xyxy) & 1u) << 12u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(4u, 12u).xyxy) & 1u) << 28u);'
 )
 bgra_new=(
     '  uint4_xe row =\n'
     '      (((halfblocks.xxyy >> uint2_xe(0u, 8u).xyxy) & 1u) << 8u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(4u, 12u).xyxy) & 1u) << 24u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(1u, 9u).xyxy) & 1u) << 4u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(5u, 13u).xyxy) & 1u) << 20u) |\n'
     '      ((halfblocks.xxyy >> uint2_xe(2u, 10u).xyxy) & 1u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(6u, 14u).xyxy) & 1u) << 16u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(3u, 11u).xyxy) & 1u) << 12u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(7u, 15u).xyxy) & 1u) << 28u);'
 )
 argb_old=(
     '  uint4_xe row =\n'
     '      (((halfblocks.xxyy >> uint2_xe(3u, 11u).xyxy) & 1u) << 4u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(7u, 15u).xyxy) & 1u) << 20u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(2u, 10u).xyxy) & 1u) << 8u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(6u, 14u).xyxy) & 1u) << 24u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(1u, 9u).xyxy) & 1u) << 12u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(5u, 13u).xyxy) & 1u) << 28u) |\n'
     '      ((halfblocks.xxyy >> uint2_xe(0u, 8u).xyxy) & 1u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(4u, 12u).xyxy) & 1u) << 16u);'
 )
 argb_new=(
     '  uint4_xe row =\n'
     '      (((halfblocks.xxyy >> uint2_xe(0u, 8u).xyxy) & 1u) << 4u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(4u, 12u).xyxy) & 1u) << 20u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(1u, 9u).xyxy) & 1u) << 8u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(5u, 13u).xyxy) & 1u) << 24u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(2u, 10u).xyxy) & 1u) << 12u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(6u, 14u).xyxy) & 1u) << 28u) |\n'
     '      ((halfblocks.xxyy >> uint2_xe(3u, 11u).xyxy) & 1u) |\n'
     '      (((halfblocks.xxyy >> uint2_xe(7u, 15u).xyxy) & 1u) << 16u);'
 )
 if bgra_old not in pf_orig or argb_old not in pf_orig:
  raise RuntimeError(f'Unexpected pixel_formats.xesli DXT3A layout in {pf_src}')
 pf_patched=pf_orig.replace(bgra_old,bgra_new,1).replace(argb_old,argb_new,1)
 pf_ov_file=vfs_dir/'pixel_formats.xesli'
 if not pf_ov_file.exists() or pf_ov_file.read_text()!=pf_patched:
  pf_ov_file.write_text(pf_patched)

 ov_spec=json.dumps({
     'version':0,
     'case-sensitive':'false',
     'roots':[
         {
             'type':'file',
             'name':str(src.resolve()),
             'external-contents':str(ov_file.resolve()),
         },
         {
             'type':'file',
             'name':str(pf_src.resolve()),
             'external-contents':str(pf_ov_file.resolve()),
         },
     ],
 })
 ov_yaml=vfs_dir/'overlay.yaml'
 if not ov_yaml.exists() or ov_yaml.read_text()!=ov_spec:
  ov_yaml.write_text(ov_spec)
 return ov_yaml,[ov_file,pf_ov_file]

vfs_overlay,vfs_files=build_vfs_overlay()
jobs=[]
for area in ['gpu','ui']:
 for p in (xenia/area/'shaders').glob('*.xesl'):
  if ('ffx_' in p.name or 'fxaa' in p.name) or not re.search(r'\.(vs|ps|cs)\.xesl$',p.name):continue
  jobs.append((area,p,p.stem.replace('.','_'),[]))
for uint in [0,1]:
 for full,bpps in [(False,[32,64]),(True,[8,16,32,64,128])]:
  for bpp in bpps:
   for msaa in [1,2,4]:
    for scaled in [False,True]:
     stem='resolve_host_color'+('_full' if full else '')
     prefix='XE_RESOLVE_HOST_COLOR_FULL_DEST' if full else 'XE_RESOLVE_HOST_COLOR'
     name=stem+('_uint' if uint else '')+f'_{bpp}bpp_{msaa}xmsaa'+('_scaled' if scaled else '')+'_cs'
     defines=[f'{prefix}_BPP={bpp}',f'XE_RESOLVE_HOST_COLOR_MSAA_SAMPLES={msaa}',f'XE_RESOLVE_HOST_COLOR_SOURCE_UINT={uint}']
     if scaled:defines+=['XE_RESOLVE_RESOLUTION_SCALED=1']
     jobs.append(('gpu',xenia/'gpu/shaders'/(stem+'_entry.xesli'),name,defines))
for msaa in [1,2,4]:
 for scaled in [False,True]:
  name=f'resolve_host_depth_32bpp_{msaa}xmsaa'+('_scaled' if scaled else '')+'_cs'
  defines=[f'XE_RESOLVE_HOST_DEPTH_MSAA_SAMPLES={msaa}']
  if scaled:defines+=['XE_RESOLVE_RESOLUTION_SCALED=1']
  jobs.append(('gpu',xenia/'gpu/shaders/resolve_host_depth_entry.xesli',name,defines))
jobs.append(('gpu',xenia/'gpu/shaders/texture_upload_repack.metal','texture_upload_repack',[]))
# [tex-load-direct] resolution-scaled loads that write the host texture directly
# (tracked wrapper around the unmodified XeniOS sources; rebuilt when it changes).
wrapper=Path(__file__).resolve().parents[1]/'shaders/texture_load_dest_texture.metal'
for p in sorted((xenia/'gpu/shaders').glob('texture_load_*_scaled.cs.xesl')):
 jobs.append(('gpu',wrapper,p.name[:-len('.cs.xesl')]+'_tex_cs',[f'XE_TEX_LOAD_SOURCE="{p.name}"'],[xenia/'gpu/shaders']))
# [resolve-to-texture] scaled host resolves that also write the sampled texture
# (tracked wrapper around the unmodified XeniOS resolve entries).
rtt_wrapper=Path(__file__).resolve().parents[1]/'shaders/resolve_dest_texture.metal'
for uint in [0,1]:
 for full,bpps in [(False,[32,64]),(True,[8,16,32,64])]:
  for bpp in bpps:
   for msaa in [1,2,4]:
    stem='resolve_host_color'+('_full' if full else '')
    prefix='XE_RESOLVE_HOST_COLOR_FULL_DEST' if full else 'XE_RESOLVE_HOST_COLOR'
    # [rtt-1x] unscaled variants too (shared-memory destination).
    for scaled in [True,False]:
     name=stem+('_uint' if uint else '')+f'_{bpp}bpp_{msaa}xmsaa'+('_scaled' if scaled else '')+'_rtt_cs'
     defines=[f'{prefix}_BPP={bpp}',f'XE_RESOLVE_HOST_COLOR_MSAA_SAMPLES={msaa}',f'XE_RESOLVE_HOST_COLOR_SOURCE_UINT={uint}',f'XE_RTT_ENTRY="{stem}_entry.xesli"']
     if scaled:defines.append('XE_RESOLVE_RESOLUTION_SCALED=1')
     jobs.append(('gpu',rtt_wrapper,name,defines,[xenia/'gpu/shaders']))
for msaa in [1,2,4]:
 jobs.append(('gpu',rtt_wrapper,f'resolve_host_depth_32bpp_{msaa}xmsaa_scaled_rtt_cs',[f'XE_RESOLVE_HOST_DEPTH_MSAA_SAMPLES={msaa}','XE_RESOLVE_RESOLUTION_SCALED=1','XE_RTT_ENTRY="resolve_host_depth_entry.xesli"'],[xenia/'gpu/shaders']))
 jobs.append(('gpu',rtt_wrapper,f'resolve_host_depth_32bpp_{msaa}xmsaa_rtt_cs',[f'XE_RESOLVE_HOST_DEPTH_MSAA_SAMPLES={msaa}','XE_RTT_ENTRY="resolve_host_depth_entry.xesli"'],[xenia/'gpu/shaders']))
# [tile-resolve] colour resolves as tile functions inside the draw pass (float
# source views, 1x/2x/4x MSAA; docs/tile-resolve-20261013.md). Same defines as the fused
# compute variant; rebuilt when any of the wrapper files changes.
tile_wrapper=rtt_wrapper.parent/'resolve_tile.metal'
tile_deps=[tile_wrapper,tile_wrapper.parent/'resolve_tile_entry.inc',rtt_wrapper]
# Integer source views: only the full-destination 64bpp case games use
# (bo2 HDR luminance chain, 1x MSAA).
tile_variants=[(full,bpp,0) for full,bpps in [(False,[32,64]),(True,[8,16,32,64])] for bpp in bpps]+[(True,64,1)]
for full,bpp,uint in tile_variants:
  stem='resolve_host_color'+('_full' if full else '')
  prefix='XE_RESOLVE_HOST_COLOR_FULL_DEST' if full else 'XE_RESOLVE_HOST_COLOR'
  for msaa in ([1] if uint else [1,2,4]):
   for scaled in [True,False]:
    name=stem+('_uint' if uint else '')+f'_{bpp}bpp_{msaa}xmsaa'+('_scaled' if scaled else '')+'_rtt_tile'
    defines=[f'{prefix}_BPP={bpp}',f'XE_RESOLVE_HOST_COLOR_MSAA_SAMPLES={msaa}',f'XE_RESOLVE_HOST_COLOR_SOURCE_UINT={uint}']
    if scaled:defines.append('XE_RESOLVE_RESOLUTION_SCALED=1')
    jobs.append(('gpu',tile_wrapper,name,defines,[xenia/'gpu/shaders'],tile_deps))
shared_mtime=max(
    [p.stat().st_mtime for a in ('gpu','ui') for p in (xenia/a/'shaders').glob('*.xesli')]
    +[Path(__file__).stat().st_mtime]+[f.stat().st_mtime for f in vfs_files]
)
def compile(job):
 area,source,name,defines=job[:4]
 includes=job[4] if len(job)>4 else []
 deps=job[5] if len(job)>5 else [source]
 dest=root/'rex'/area.replace('gpu','graphics')/'shaders/bytecode/metal'/(name+'.h')
 # Shared .xesli headers (including the VFS-overlaid resolve.xesli) count as deps too.
 if dest.exists() and dest.stat().st_mtime>=max([d.stat().st_mtime for d in deps]+[shared_mtime]):return None
 dest.parent.mkdir(parents=True,exist_ok=True)
 with tempfile.TemporaryDirectory(prefix='rex-metal-helper-') as tmp:
  air=Path(tmp)/'shader.air';lib=Path(tmp)/'shader.metallib'
  cmd=[str(metal_bin/'metal'),'-x','metal',*metal_target_flags,'-D','SHADING_LANGUAGE_MSL_XE=1','-w','-ivfsoverlay',str(vfs_overlay),'-I',str(source.parent)]
  for inc in includes:cmd+=['-I',str(inc)]
  for d in defines:cmd+=['-D',d]
  cmd+=['-c',str(source),'-o',str(air)]
  result=subprocess.run(cmd,capture_output=True,text=True)
  if result.returncode:return name+': '+result.stderr
  result=subprocess.run([str(metal_bin/'metallib'),str(air),'-o',str(lib)],capture_output=True,text=True)
  if result.returncode:return name+': '+result.stderr
  data=lib.read_bytes()
  dest.write_text('#pragma once\n#include <cstdint>\nconst uint8_t '+name+'_metallib[] = {\n'+','.join(str(v) for v in data)+'\n};\n')
 return None
with ThreadPoolExecutor(max_workers=max_jobs) as pool:errors=[e for e in pool.map(compile,jobs) if e]
(root/'helper-errors.log').write_text('\n'.join(errors))
print('Helper jobs:',len(jobs),'failed:',len(errors))
if errors:print('\n'.join(errors[:3]))
raise SystemExit(bool(errors))
