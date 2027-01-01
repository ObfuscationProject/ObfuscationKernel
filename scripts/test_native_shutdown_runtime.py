#!/usr/bin/env python3
"""Exercise native shutdown authority and real runtime retirement with a hosted backend ledger."""
from pathlib import Path
import argparse,hashlib,json,os,shutil,subprocess,sys

from hosted_objects import cached_cxx

ARCHES=('x86_64',)
DIRECTORIES=('core','rescue','driver','fs','gui','interrupt','ipc','memory','net','posix','sched','smp','syscall','user')

def sha(path):
 return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def main():
 parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
 parser.add_argument('--arch',choices=('all',*ARCHES),default='x86_64');parser.add_argument('--sanitize',action='store_true');parser.add_argument('--cxx',default='g++');parser.add_argument('--power',action='store_true',help='Exercise actual scalar power dispatch and queued-step boundary');args=parser.parse_args()
 root=Path(__file__).resolve().parents[1];out=args.output.resolve();out.mkdir(parents=True,exist_ok=False);source=out/'source'
 arches=ARCHES if args.arch=='all' else (args.arch,)
 record=dict(status='preparing',scope='Hosted actual runtime/page/object implementation, selected architecture profiles. Mock trap/copy/mapping backends; no guest, hardware isolation, physical or SMP evidence.',sanitizer=args.sanitize,leak_detection=False,architectures=list(arches),source_sha256={},commands=[],rows=[])
 def save():
  p=out/'result.json.tmp';p.write_text(json.dumps(record,indent=2)+'\n');p.replace(out/'result.json')
 def run(argv,label):
  env=dict(os.environ,XMAKE_ROOT='y',ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
  for name in ('CPATH','CPLUS_INCLUDE_PATH','C_INCLUDE_PATH','LIBRARY_PATH','GCC_EXEC_PREFIX','COMPILER_PATH'):env.pop(name,None)
  cmd=list(map(str,argv));result=subprocess.run(cmd,cwd=source,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
  log=out/(label+'.log');log.write_bytes(result.stdout);record['commands'].append(dict(argv=cmd,returncode=result.returncode,log=log.name,log_sha256=sha(log)));save()
  if result.returncode:raise RuntimeError(label+' failed; retained '+str(log))
  return result.stdout.decode()
 save()
 try:
  sources=['tests/host/native_power_dispatch_tests.cpp' if args.power else 'tests/host/native_shutdown_runtime_tests.cpp']
  if args.power:
   sources.extend(str(p.relative_to(root)) for p in sorted((root/'src/window').glob('*.cpp')))
  for directory in DIRECTORIES:
   sources.extend(str(p.relative_to(root)) for p in sorted((root/'src'/directory).rglob('*.cpp')) if p.name not in ('entry.cpp','kernel_main.cpp','runtime.cpp') and p.parent.name != 'runtime')
  sources.extend(['src/arch/arch.cpp', 'tests/host/native_power_backend_model.cpp' if args.power else 'src/arch/terminal_power.cpp'])
  files={root/'tests/host/native_clock_model.hpp'}|{root/name for name in sources}|{root/'src/user/runtime.cpp',*(root/'src/user/runtime').glob('*.cpp'),Path(__file__).resolve()}
  for base in ('include','src','tests'):
   files.update(p for p in (root/base).rglob('*') if p.is_file() and p.suffix in ('.hpp','.h','.inc'))
  files.update(root/f'src/arch/{arch}/ops.cpp' for arch in ARCHES)
  files.add(root / 'scripts/hosted_objects.py')
  for path in sorted(files):
   name=str(path.relative_to(root));digest=sha(path);target=source/name;target.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(path,target)
   if sha(target)!=digest or sha(path)!=digest:raise ValueError('snapshot changed: '+name)
   record['source_sha256'][name]=digest
  cxx=Path(shutil.which(args.cxx) or args.cxx).resolve();xmake=Path(shutil.which('xmake') or '').resolve()
  if not cxx.is_file() or not xmake.is_file():raise ValueError('xmake and compiler required')
  record['tool_sha256']={str(p):sha(p) for p in (cxx,xmake)}
  cxx = cached_cxx(source, cxx, record)
  flags=['-frtti','-Wall','-Wextra','-Wpedantic','-Werror','-ffunction-sections','-fdata-sections'];ld=['-Wl,--gc-sections']
  # The power model enables layout-changing page pool probes in its runtime unit.
  if args.power:flags+=['-DOK_ENABLE_TEST_POINTS']
  if args.sanitize:flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie'];ld+=['-fsanitize=address,undefined','-no-pie']
  lua=['set_project("hosted-native-shutdown-runtime")','set_languages("c++23")','set_optimize("fast")','toolchain("poll-host")','    set_kind("standalone")','    set_toolset("cxx", '+json.dumps(str(cxx))+')','    set_toolset("ld", '+json.dumps(str(cxx))+')','toolchain_end()']
  for arch in arches:
   lua += ['target("native-shutdown-runtime-'+arch+'")','    set_kind("binary")','    set_toolchains("poll-host")','    add_includedirs("include")','    set_targetdir("bin")','    add_defines("OK_ARCH_TARGET_'+arch.upper()+'", "OK_NATIVE_SIGNAL_RUNTIME", "OK_ENABLE_TEST_POINTS")','    add_cxxflags('+', '.join(json.dumps(s) for s in flags)+', {force=true})','    add_ldflags('+', '.join(json.dumps(s) for s in ld)+', {force=true})','    add_files('+', '.join(json.dumps(s) for s in [*sources,f'src/arch/{arch}/ops.cpp'])+')','target_end()']
  (source/'xmake.lua').write_text('\n'.join(lua)+'\n');record['generated_project_sha256']=sha(source/'xmake.lua');record['status']='running';save()
  run([xmake,'f','-P',source,'-c','-y','--ccache=n'],'configure')
  for arch in arches:
   run([xmake,'build','-P',source,'-j2','-v','native-shutdown-runtime-'+arch],arch+'-build')
   binary=source/'bin'/('native-shutdown-runtime-'+arch)
   for mode in (('wire','policy','preflight','pending','periodic','periodic-failure','periodic-timeout','window-checkpoint','console','control','reservations','halt','revoked','reboot','reboot-preflight','display-refused','display-stuck','display-late','display-seal','udp-closed','udp-open','udp-neighbours','udp-gate','udp-inflight','udp-stuck','udp-fault','udp-submit-fault','udp-late','udp-giveup','udp-secondary','module-unknown','module-defunct','module-attached','module-unattached','module-reset','module-stuck','module-stop','module-failure','tcp-owner',
                  'tcp-established','tcp-close-wait','tcp-fin-wait-1','tcp-fin-wait-2','tcp-closing',
                  'tcp-last-ack','tcp-time-wait','tcp-retry','tcp-reset','tcp-listener','link-retired') if args.power else ('clean','shared','mapped','mapped-mixed','mapped-unsupported','mapped-unsupported-mixed','mapped-leak','borrow','table-failure','orphan')):
    output=run([binary,mode],arch+'-'+mode+'-run')
    expected=('NATIVE_POWER_DISPATCH_PASS' if args.power else 'NATIVE_SHUTDOWN_RUNTIME_PASS')+' mode='+mode+' hosted=1 backend_mock=1 guest=0 isolation=0'
    if expected not in output:raise ValueError('missing exact shutdown runtime marker')
    record['rows'].append(dict(architecture=arch,mode=mode,status='passed',binary_sha256=sha(binary),output=output.strip()));save();print('PASS',arch,mode,'hosted native shutdown runtime',flush=True)
  for name,digest in record['source_sha256'].items():
   if sha(source/name)!=digest:raise ValueError('retained source changed: '+name)
  record['status']='passed'
 except BaseException as error:record.update(status='failed',error=repr(error));save();raise
 save()
if __name__=='__main__':main()
