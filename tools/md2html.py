#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Markdown → HTML для друку в PDF (tools/mk_pdf.sh). Лише те, що є в документах проєкту:
заголовки, абзаци, списки (- і 1.), таблиці, блоки коду ```, `код`, **жирний**, [посилання](адреса).
    md2html.py вихід.html вхід1.md [вхід2.md …]   — кілька файлів = один документ (розрив сторінки між ними)"""
import html, os, re, sys


BASE = '.'  # тека поточного .md — для відносних шляхів картинок


def img(m):
    src = m.group(2)
    if not re.match(r'[a-z]+:', src):
        src = 'file://' + os.path.abspath(os.path.join(BASE, src))
    return '<img alt="%s" src="%s">' % (m.group(1), src)


def inline(t):
    t = html.escape(t, quote=False)
    t = re.sub(r'!\[([^\]]*)\]\(([^)]+)\)', img, t)
    t = re.sub(r'`([^`]+)`', lambda m: '<code>%s</code>' % m.group(1), t)
    t = re.sub(r'\*\*(.+?)\*\*', r'<b>\1</b>', t)
    t = re.sub(r'\[([^\]]+)\]\(([^)]+)\)', r'<a href="\2">\1</a>', t)
    return t


def convert(text):
    lines, out, i = text.split('\n'), [], 0
    while i < len(lines):
        l = lines[i]
        if l.startswith('```'):
            code = []
            i += 1
            while i < len(lines) and not lines[i].startswith('```'):
                code.append(lines[i])
                i += 1
            out.append('<pre>%s</pre>' % html.escape('\n'.join(code)))
        elif l.startswith('|'):
            rows = []
            while i < len(lines) and lines[i].startswith('|'):
                rows.append([c.strip() for c in lines[i].strip().strip('|').split('|')])
                i += 1
            out.append('<table>')
            for k, r in enumerate(rows):
                if k == 1 and all(re.fullmatch(r':?-+:?', c) for c in r):
                    continue
                tag = 'th' if k == 0 else 'td'
                out.append('<tr>' + ''.join('<%s>%s</%s>' % (tag, inline(c), tag) for c in r) + '</tr>')
            out.append('</table>')
            continue
        elif re.match(r'#{1,4} ', l):
            n = len(l.split(' ')[0])
            out.append('<h%d>%s</h%d>' % (n, inline(l[n + 1:]), n))
        elif re.match(r'(- |\d+\. )', l):
            ordered = bool(re.match(r'\d+\. ', l))
            items = []
            while i < len(lines) and (re.match(r'(- |\d+\. )', lines[i]) or (lines[i].startswith('  ') and lines[i].strip())):
                if re.match(r'(- |\d+\. )', lines[i]):
                    items.append(re.sub(r'^(- |\d+\. )', '', lines[i]))
                else:
                    items[-1] += ' ' + lines[i].strip()
                i += 1
            tag = 'ol' if ordered else 'ul'
            out.append('<%s>%s</%s>' % (tag, ''.join('<li>%s</li>' % inline(x) for x in items), tag))
            continue
        elif l.startswith('> '):
            quote = [l[2:]]
            while i + 1 < len(lines) and lines[i + 1].startswith('> '):
                i += 1
                quote.append(lines[i][2:])
            out.append('<blockquote>%s</blockquote>' % inline(' '.join(quote)))
        elif l.strip():
            para = [l]
            while i + 1 < len(lines) and lines[i + 1].strip() and not re.match(r'(#|\||- |\d+\. |```|> )', lines[i + 1]):
                i += 1
                para.append(lines[i])
            out.append('<p>%s</p>' % inline(' '.join(para)))
        i += 1
    return '\n'.join(out)


CSS = """body{font-family:-apple-system,Helvetica,Arial,sans-serif;font-size:10.5pt;line-height:1.4;margin:14mm;color:#111}
h1{font-size:18pt;margin:0 0 8pt}h2{font-size:14pt;margin:18pt 0 6pt;border-bottom:1px solid #ccc;padding-bottom:2pt}
h3{font-size:11.5pt;margin:12pt 0 4pt}table{border-collapse:collapse;width:100%;margin:6pt 0;page-break-inside:auto}
tr{page-break-inside:avoid}th,td{border:1px solid #bbb;padding:3pt 5pt;vertical-align:top;text-align:left}th{background:#eee}
code{font-family:Menlo,monospace;font-size:8.8pt;background:#f2f2f2;padding:0 2pt;border-radius:2pt}
pre{font-family:Menlo,monospace;font-size:8.8pt;background:#f2f2f2;padding:6pt 8pt;border-radius:4pt;white-space:pre-wrap}
blockquote{margin:6pt 0;padding:4pt 8pt;border-left:3pt solid #e0a000;background:#fff8e6}
li{margin:2pt 0}a{color:#0645ad;text-decoration:none}img{display:block;max-width:100%;margin:6pt auto;page-break-inside:avoid}.doc+.doc{page-break-before:always}"""

if __name__ == '__main__':
    dst, srcs = sys.argv[1], sys.argv[2:]
    texts = [open(s, encoding='utf-8').read() for s in srcs]
    title = next((x[2:].strip() for x in texts[0].split('\n') if x.startswith('# ')), srcs[0])
    parts = []
    for src, t in zip(srcs, texts):
        BASE = os.path.dirname(os.path.abspath(src))
        parts.append('<div class="doc">%s</div>' % convert(t))
    body = '\n'.join(parts)
    open(dst, 'w', encoding='utf-8').write('<!doctype html><html lang="uk"><head><meta charset="utf-8"><title>%s</title>'
                                           '<style>%s</style></head><body>%s</body></html>' % (html.escape(title), CSS, body))
