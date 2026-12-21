from pathlib import Path
import hashlib,subprocess,os,re,sys
p=Path(__file__).resolve().parent
linux=sys.platform.startswith('linux')
import shutil
if not __debug__:
    sys.exit("Run without Python optimization so that proof checks are active")
if len(sys.argv) != 2 or not re.fullmatch(r"[a-zA-Z0-9_-]+", sys.argv[1]):
    sys.exit("Usage: python -B proof/check.py NEW_RUN_NAME")


def exe(n):
    env = n.upper().replace("-", "_")
    command = shutil.which(os.environ.get(env, n))
    if command is None:
        sys.exit(f"Set {env} or put {n} on PATH")
    return Path(command).resolve()


runs = Path(os.environ.get("ANTT_RUNS", p / "runs")).resolve()
root = runs / sys.argv[1]
assert root.parent.resolve()==runs
root.mkdir(parents=True)
src=(p/'model/src/Lib.antt').read_text(encoding='utf8')
items=re.findall(r'^pub (\w+) :',src,re.M)
assert len(items)==len(set(items))==31
def sha(f):return hashlib.sha256(f.read_bytes()).hexdigest()
def run(name,tool,args,folder):
 r=subprocess.run([exe(tool)]+args,cwd=folder,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=120)
 (root/(name+'.log')).write_bytes(r.stdout)
 return r.returncode,r.stdout.decode('utf8','replace')
with (root/'inputs.txt').open('w') as f:
 for v in (exe('antt'),exe('antt-core'),p/'model/src/Lib.antt'):print(sha(v),v.name,file=f)
folder=p/'model'
rc,log=run('check','antt',['check','--no-cache','src'],folder)
assert rc==0 and '0 with holes' in log,log[-850:]
core=root/'spectrum.core.antt'
with core.open('wb') as f:subprocess.run([exe('antt'),'print','--no-cache','src/Lib.antt'],stdout=f,cwd=folder,check=True)
args=[]
for n in items:args+=['--show','Restore.'+n]
for kernel in (['new','proved'] if linux else ['new']):
 rc,log=run(kernel,'antt-core',['--kernel',kernel,*args,str(core)],folder)
 assert rc==0 and all('Restore.'+n in log for n in items) and log.count('axioms: none')==len(items) and 'native extensions enabled: none' in log and 'items that took an answer from native code: 0' in log,log[-800:]
 print(kernel,len(items),sha(core),flush=True)
for name,a,b in [('failure','decide off on on = protectFile','decide off on on = skipFile'),('fold','choose on b s = s','choose on b s = b'),('replay','choose off b s = b','choose off b s = s'),('overflow','excess zero n = n','excess zero n = zero'),('restore','restoreBase off previous saved = previous','restoreBase off previous saved = saved'),('priority','pick off on b = temporary','pick off on b = backup')]:
 assert src.count(a)==1
 folder=root/name
 (folder/'src').mkdir(parents=True)
 (folder/'src/Lib.antt').write_bytes(src.replace(a,b).encode())
 (folder/'antt-project.json').write_bytes((p/'model/antt-project.json').read_bytes())
 rc,log=run(name,'antt',['check','--no-cache','src'],folder)
 assert rc!=0 and ('BoundaryMismatch' in log or 'TypeMismatch' in log),log[:300]
 print(name,'REJECTED')
print('PASS')
