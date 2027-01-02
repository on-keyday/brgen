#!/usr/bin/env python3
"""Checks every package, also the indirect ones, that the package-lock.json files of the
working tree add or change against a commit: its age, its install scripts, its integrity
against the registry, and what OSV reports (MAL- is malware). Exits with 1 for malware,
a package that is too young, a wrong integrity, or one that is not from the registry.

Updating without installing or running anything (the date is 14 days ago):
    npm update --package-lock-only --ignore-scripts --before=<date>

Usage: python script/check_npm_update.py [base commit, HEAD] [days, 14]
"""
import json,subprocess,sys,urllib.request,urllib.parse,datetime,concurrent.futures as cf,collections
base=sys.argv[1] if len(sys.argv)>1 else 'HEAD'; days=int(sys.argv[2]) if len(sys.argv)>2 else 14
now=datetime.datetime.now(datetime.timezone.utc); bad=[]
def git(*a): return subprocess.run(['git',*a],capture_output=True,check=True).stdout.decode('utf-8')
def pk(text):
    out={}
    for k,v in json.loads(text)['packages'].items():
        if k and 'node_modules/' in k and not v.get('link') and v.get('resolved','').startswith('https://registry.npmjs.org/'):
            out[(v.get('name') or k.rsplit('node_modules/',1)[1],v['version'])]=v
        elif k and v.get('resolved','').startswith('http'): bad.append(f"{k} is not from the registry: {v['resolved']}")
    return out
new,old={},{}
root=git('rev-parse','--show-toplevel').strip()
for p in git('ls-files','--full-name',':/*package-lock.json').split():
    new|=pk(open(f'{root}/{p}',encoding='utf-8').read())
    if git('ls-tree',base,f':/{p}'): old|=pk(git('show',f'{base}:{p}'))
ch=sorted(k for k in new if k not in old); gone=sorted(k for k in old if k not in new)
oldv=collections.defaultdict(set)
for n,v in old: oldv[n].add(v)
def get(u,data=None):
    return json.load(urllib.request.urlopen(urllib.request.Request(u,data,{'Content-Type':'application/json'}),timeout=40))
def reg(n): return n,get('https://registry.npmjs.org/'+urllib.parse.quote(n,safe='@'))
names=sorted({n for n,_ in ch})
with cf.ThreadPoolExecutor(8) as ex: meta=dict(ex.map(reg,names))
print(len(new),'packages,',len(ch),'new or changed,',len(names),'names;',len(gone),'left')
ages=[]
for n,v in ch:
    m=meta[n]; t=datetime.datetime.fromisoformat(m['time'][v].replace('Z','+00:00')); age=(now-t).days; ages.append((age,n,v))
    if age<days: bad.append(f'{n} {v} is {age} days old')
    d=m['versions'][v]; note=[]
    if d['dist'].get('integrity')!=new[(n,v)].get('integrity'): bad.append(f'{n} {v}: the integrity differs from the registry')
    if new[(n,v)].get('hasInstallScript'):
        was=any(old[(n,o)].get('hasInstallScript') for o in oldv[n]); note.append('install script'+('' if was else ' NEW'))
    if d.get('deprecated'): note.append('deprecated')
    if n not in oldv: note.append('new name')
    prov=lambda x: bool(x['dist'].get('attestations'))
    if oldv[n] and any(o in m['versions'] and prov(m['versions'][o]) for o in oldv[n]) and not prov(d): note.append('PROVENANCE LOST')
    if note: print(f'  {n} {sorted(oldv[n])} -> {v} ({age} d):',', '.join(note))
ages.sort(); print('youngest:',ages[:8])
def osv(keys):
    r=[]
    for i in range(0,len(keys),500):
        q={'queries':[{'package':{'ecosystem':'npm','name':n},'version':v} for n,v in keys[i:i+500]]}
        r+=get('https://api.osv.dev/v1/querybatch',json.dumps(q).encode())['results']
    return {k:[x['id'] for x in y.get('vulns',[])] for k,y in zip(keys,r) if y.get('vulns')}
a,b=osv(sorted(new)),osv(sorted(old))
print('OSV before:',sum(map(len,b.values())),'reports in',len(b),'packages; after:',sum(map(len,a.values())),'in',len(a))
bad+=[f'{n} {v}: malware, {ids}' for (n,v),ids in a.items() if any(i.startswith('MAL-') for i in ids)]
for k,v in a.items(): print('  left',*k,v)
for b in bad: print('BAD',b)
print('OK' if not bad else f'{len(bad)} to look at')
sys.exit(bool(bad))
