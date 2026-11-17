# Private build dir only: replace the codegen custom command with a no-op that writes an empty depfile,
# so the shared ~/Games/Xbox360/bo2-build/generated tree is reused, never rewritten.
import re,sys
p=sys.argv[1]+'/build.ninja'; L=open(p).read().split('\n'); n=0
for i,l in enumerate(L):
    if l.startswith('  COMMAND = cd ') and 'rexglue codegen' in l:
        d=re.search(r'(CMakeFiles/d/[0-9a-f]+\.d)',l).group(1)
        st=re.search(r'gccdepfile .*? (\S+/codegen\.d)',l).group(1).replace('codegen.d','codegen.build.stamp')
        L[i]=f"  COMMAND = mkdir -p CMakeFiles/d && printf '%s: \\n' '{st}' > {d}"; n+=1
open(p,'w').write('\n'.join(L)); print('patched',n)
