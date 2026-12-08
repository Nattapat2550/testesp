import re,sys
src=open(sys.argv[1],encoding='utf-8').read()
lines=src.split('\n')
# skip raw string blocks
out=[];inraw=False;protos=[];first=None
pat=re.compile(r'^((?:static\s+|const\s+)*[A-Za-z_][\w:<>]*[\s\*&]+)([A-Za-z_]\w*)\s*\(([^;{]*)\)\s*\{')
for i,l in enumerate(lines):
    if 'R"rawliteral(' in l: inraw=True
    if inraw:
        if ')rawliteral"' in l: inraw=False
        continue
    m=pat.match(l)
    # like Arduino IDE, add no prototype when the sketch already declares one
    if m and re.search(r'^(?:static )?(?:void|bool|int|float|String) *'+m.group(2)+r'\s*\([^;{)]*\)\s*;',src,re.M): continue
    if m and m.group(2) not in ('if','for','while','switch') and not m.group(1).strip().startswith(('return','else')):
        args=re.sub(r'\s*=\s*("[^"]*"|[^,)]+)','',m.group(3))
        protos.append(f'{m.group(1).strip()} {m.group(2)}({args});')
        if first is None: first=i
lines.insert(first,'\n'.join(protos))
sys.stdout.write('#include <Arduino.h>\n'+'\n'.join(lines))
