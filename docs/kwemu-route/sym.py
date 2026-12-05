import subprocess, sys, json
syms=[l.split() for l in subprocess.run(['nm','-n','capture'],capture_output=True,text=True).stdout.splitlines()]
syms=[(int(s[0],16),s[2]) for s in syms if len(s)==3]
man={l.split()[0]:l.split()[1] for l in open('replay.txt') if not l.startswith(('region','tb','tlb'))}
slide=int(man['anchor_main'],16)-[a for a,n in syms if n=='_main'][0]
if sys.argv[1]=='addr':
    t=int(sys.argv[2],16)-slide; print([n for a,n in syms if a<=t][-1])
else:  # names -> runtime addresses
    print(json.dumps({n:hex([a for a,s in syms if s=='_'+n+'_x86_64'][0]+slide) for n in sys.argv[2:]}))
