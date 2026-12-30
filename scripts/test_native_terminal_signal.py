#!/usr/bin/env python3
"""Run Linux terminal waits on the actual runtime: PTY read/write/ppoll of the Linux personality on all ten profiles,
caught signals interrupting PTY and console waits (EINTR, SA_RESTART, partial writes) and PTY VTIME timers.

The model runs on the queue path (the run queues; it sets the other queued
threads aside for each step it steers). A signal interrupting a parked wait
is settled after pick (the (pid, tid) scan and its legacy_select option went
in smp-scaling WP6)."""
from pathlib import Path
import argparse,hashlib,json,os,re,shutil,subprocess,resource,sys

from hosted_objects import cached_cxx

ARCHES=('x86_64',)
DIRECTORIES=('core','rescue','driver','fs','gui','interrupt','ipc','memory','net','posix','sched','smp','syscall','user')

def sha(path):
 return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def main():
 parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
 parser.add_argument('--arch',choices=('all',*ARCHES),default='all');parser.add_argument('--sanitize',action='store_true');parser.add_argument('--cxx',default='g++');args=parser.parse_args()
 resource.setrlimit(resource.RLIMIT_CORE,(0,0))
 root=Path(__file__).resolve().parents[1];out=args.output.resolve();out.mkdir(parents=True,exist_ok=False);source=out/'source'
 arches=ARCHES if args.arch=='all' else (args.arch,)
 record=dict(status='preparing',scope='Hosted actual runtime/page/object implementation, selected architecture profiles. Mock trap/copy/mapping backends; no guest, hardware isolation, physical or SMP evidence.',sanitizer=args.sanitize,leak_detection=False,architectures=list(arches),source_sha256={},commands=[],rows=[])
 def save():
  p=out/'result.json.tmp';p.write_text(json.dumps(record,indent=2)+'\n');p.replace(out/'result.json')
 def run(argv,label):
  env=dict(os.environ,XMAKE_ROOT='y',XMAKE_GLOBALDIR=str(out/'xmake-global'),XMAKE_TMPDIR=str(out/'xmake-tmp'),ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
  for name in ('CPATH','CPLUS_INCLUDE_PATH','C_INCLUDE_PATH','LIBRARY_PATH','GCC_EXEC_PREFIX','COMPILER_PATH'):env.pop(name,None)
  cmd=list(map(str,argv));result=subprocess.run(cmd,cwd=source,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
  log=out/(label+'.log');log.write_bytes(result.stdout);record['commands'].append(dict(argv=cmd,returncode=result.returncode,log=log.name,log_sha256=sha(log)));save()
  if result.returncode:raise RuntimeError(label+' failed; retained '+str(log))
  return result.stdout.decode()
 save()
 try:
  sources=['tests/host/native_terminal_signal_tests.cpp']
  for directory in DIRECTORIES:
   sources.extend(str(p.relative_to(root)) for p in sorted((root/'src'/directory).rglob('*.cpp')) if p.name not in ('entry.cpp','kernel_main.cpp','runtime.cpp') and p.parent.name != 'runtime')
  sources.extend(('src/arch/arch.cpp', 'src/arch/terminal_power.cpp'))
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
  flags=['-DOK_HOSTED_LOCK_MODEL','-DOK_LOCK_DEBUG','-pthread','-frtti','-Wall','-Wextra','-Wpedantic','-Werror','-ffunction-sections','-fdata-sections'];ld=['-pthread','-Wl,--gc-sections']
  if args.sanitize:flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie'];ld+=['-fsanitize=address,undefined','-no-pie']
  lua=['set_project("hosted-native-terminal-signal")','set_languages("c++23")','set_optimize("fast")','toolchain("poll-host")','    set_kind("standalone")','    set_toolset("cxx", '+json.dumps(str(cxx))+')','    set_toolset("ld", '+json.dumps(str(cxx))+')','toolchain_end()']
  for arch in arches:
   for variant,defines in (('',''),):
    lua += ['target("native-terminal-signal-'+variant+arch+'")','    set_kind("binary")','    set_toolchains("poll-host")','    add_includedirs("include")','    set_targetdir("bin")','    add_defines("OK_ARCH_TARGET_'+arch.upper()+'"'+defines+')','    add_cxxflags('+', '.join(json.dumps(s) for s in flags)+', {force=true})','    add_ldflags('+', '.join(json.dumps(s) for s in ld)+', {force=true})','    add_files('+', '.join(json.dumps(s) for s in [*sources,f'src/arch/{arch}/ops.cpp'])+')','target_end()']
  (source/'xmake.lua').write_text('\n'.join(lua)+'\n');record['generated_project_sha256']=sha(source/'xmake.lua');record['status']='running';save()
  run([xmake,'f','-P',source,'-c','-y','--ccache=n'],'configure')
  for arch in arches:
   for variant,selection in (('','queue'),):
    name='native-terminal-signal-'+variant+arch
    run([xmake,'build','-P',source,'-j2','-v',name],variant+arch+'-build')
    binary=source/'bin'/name;output=run([binary],variant+arch+'-run')
    if not re.search(r'^NATIVE_TERMINAL_SIGNAL_RUNTIME_PASS linux_calls=[0-9]+ profiles=10 eintr=1 restart=1 partial_write=1 console_read=1 poll=1 vtime=1 job_control_park=1 hosted=1 guest=0$',output,re.M):raise ValueError('missing exact success marker')
    record['rows'].append(dict(architecture=arch,selection=selection,status='passed',binary_sha256=sha(binary),output=output.strip()));save();print('PASS',arch,selection,'hosted Linux terminal waits (PTY I/O and ppoll on ten profiles, EINTR, SA_RESTART, partial writes, console reads, VTIME, job-control park)',flush=True)
  for name,digest in record['source_sha256'].items():
   if sha(source/name)!=digest:raise ValueError('retained source changed: '+name)
  record['status']='passed'
 except BaseException as error:record.update(status='failed',error=repr(error));save();raise
 save()
if __name__=='__main__':main()
