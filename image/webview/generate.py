#!/usr/bin/env python3
"""generate.py SOURCES OUT: classes that implement all of Android's WebView interfaces, by doing
nothing. A setter of the settings is remembered for its getter; everything else gives 0 or null.
What matters is in src, on top of these."""
import re, sys
src, out = sys.argv[1:]
PKG = 'com/android/webview/chromium'

def text(name):
    s = open(f'{src}/{name}.java').read()
    s = re.sub(r'"(\\.|[^"\\])*"', '""', re.sub(r'/\*.*?\*/', '', re.sub(r'//[^\n]*', '', s), flags=re.S))
    return s
def body(s, kind, name):
    at = s.index('{', re.search(rf'\b{kind}\s+{name}\b', s).start()); depth = 0
    for i in range(at, len(s)):
        depth += (s[i] == '{') - (s[i] == '}')
        if not depth: return s[at + 1:i]
def flat(s):                                    # without what is inside of nested braces
    r, depth = '', 0
    for c in s:
        if c == '}': depth -= 1; r += ';' if not depth else ''; continue
        if c == '{': depth += 1
        if not depth: r += c
    return r
ANNOTATION = re.compile(r'@(?!interface)[\w.]+(\s*\([^()]*\))?\s*')
def methods(s, abstract):
    for m in flat(s).split(';'):
        m = ' '.join(ANNOTATION.sub('', m).split())
        got = re.fullmatch(r'((?:public |protected |abstract |synchronized )*)([\w.<>\[\], ?]+?) (\w+) ?\((.*)\)(?: throws .*)?', m)
        if not got or m.startswith(('default', 'public default', 'static', 'public static')): continue
        if abstract and 'abstract' not in got[1]: continue
        yield ('protected' if 'protected' in got[1] else 'public'), got[2], got[3], got[4].replace('final ', '')
ZERO = {'void': '', 'boolean': 'return false;', 'int': 'return 0;', 'long': 'return 0;', 'float': 'return 0;'}
BOX = {'boolean': 'Boolean', 'int': 'Integer', 'long': 'Long', 'float': 'Float'}
def write(name, of, body_text, imports):
    open(f'{out}/{PKG}/{name}.java', 'w').write('package com.android.webview.chromium;\n' + '\n'.join(sorted(set(imports))) +
        f'\nimport android.webkit.*;\n@SuppressWarnings("all")\nabstract class {name} {of} {{\n{body_text}}}\n')
def plain(ms): return ''.join(f'    {v} {t} {n}({a}) {{ {ZERO.get(t, "return null;")} }}\n' for v, t, n, a in ms)
def imports(s): return [l for l in re.findall(r'^import [^\n]*;', s, re.M) if 'annotation' not in l and 'compat' not in l and 'DataFormat' not in l and 'android.internal' not in l]

provider = text('WebViewProvider')
extra = ['import android.webkit.WebViewProvider.ViewDelegate;', 'import android.webkit.WebViewProvider.ScrollDelegate;']
seen, all_ = set(), []
inner = body(provider, 'interface', 'WebViewProvider')
for part in inner, body(inner, 'interface', 'ViewDelegate'), body(inner, 'interface', 'ScrollDelegate'):
    for m in methods(part, False):
        if (m[2], m[3]) not in seen: seen.add((m[2], m[3])); all_.append(m)
write('EmptyWebView', 'implements WebViewProvider, WebViewProvider.ViewDelegate, WebViewProvider.ScrollDelegate', plain(all_), imports(provider) + extra)
statics = body(text('WebViewFactoryProvider'), 'interface', 'Statics')
write('EmptyStatics', 'implements WebViewFactoryProvider.Statics', plain(methods(statics, False)), imports(text('WebViewFactoryProvider')))
for name in 'CookieManager', 'WebViewDatabase', 'WebIconDatabase', 'ServiceWorkerController', 'TracingController', 'WebBackForwardList', 'WebHistoryItem', 'WebMessagePort':
    s = text(name)
    write('Empty' + name, 'extends ' + name, plain(methods(body(s, 'class', name), True)), imports(s))
for name in 'WebSettings', 'ServiceWorkerWebSettings':
    s = text(name); r = '    abstract Object get(String name);\n    abstract void set(String name, Object value);\n'
    for v, t, n, a in methods(body(s, 'class', name), True):
        if n.startswith('set') and a and ',' not in a: r += f'    {v} {t} {n}({a}) {{ set("{n[3:]}", {a.split()[-1]}); }}\n'
        elif n.startswith('get') and not a: r += f'    {v} {t} {n}() {{ Object o = get("{n[3:]}"); return ' + (f'o == null ? {"false" if t == "boolean" else "0"} : ({BOX[t]}) o' if t in BOX else f'({t}) o') + '; }\n'
        else: r += f'    {v} {t} {n}({a}) {{ {ZERO.get(t, "return null;")} }}\n'
    write('Empty' + name, 'extends ' + name, r, imports(s))
