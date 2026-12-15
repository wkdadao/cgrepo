#!/usr/bin/env python3
"""Build the dark handbook from its maintained Markdown source.

Requires Python-Markdown and WeasyPrint; use a local venv.
Fonts: Noto Sans CJK SC and DejaVu Sans Mono (or equivalent installed fonts).
"""
from pathlib import Path
import argparse
import html
import re
import markdown
from weasyprint import HTML

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / 'HFT_Middleware_Architecture_CN.md'
OUTPUT = ROOT / 'HFT_Middleware_Architecture_CN_Dark.pdf'

CSS = '''
@page {
  size: A4; margin: 17mm 16mm 18mm; background: #101925;
  @top-left { content: "HFT MIDDLEWARE / THIRD EDITION"; color: #7f9baa; font: 7pt "DejaVu Sans"; }
  @top-right { content: string(chapter); color: #7f9baa; font: 6.5pt "Noto Sans CJK SC"; }
  @bottom-left { content: "C++ / MESSAGING / RELIABLE TRADING"; color: #7f9baa; font: 6.5pt "DejaVu Sans"; }
  @bottom-right { content: counter(page) " / " counter(pages); color: #9bb8c6; font: 8pt "DejaVu Sans"; }
}
@page :first { @top-left {content:none} @top-right{content:none} @bottom-left{content:none} }
* { box-sizing: border-box; }
html { background: #101925; }
body { font-family: "Noto Sans CJK SC", sans-serif; font-size:10.4pt; line-height:1.68; color:#dce6ee; margin:0; }
.cover { height:253mm; position:relative; break-after:page; padding-top:30mm; }
.cover .eyebrow { color:#6ecbc7; font:9pt "DejaVu Sans"; letter-spacing:1.5pt; }
.cover h1 { font:700 39pt/1.15 "DejaVu Sans"; color:#f2f7fb; margin:20mm 0 9mm; bookmark-level:none; }
.cover .cn { font-size:21pt; font-weight:700; color:#e7f1f8; }
.cover .subtitle { font-size:14pt; color:#7ed3d1; margin-top:4mm; }
.cover .line { width:58mm; height:3pt; background:#63c4bf; margin:13mm 0; }
.cover .lead { font-size:12pt; line-height:1.9; max-width:152mm; }
.cover .meta { position:absolute; bottom:7mm; color:#91aebe; font-size:9pt; }
h2 { color:#f0f6fa; font-size:21pt; line-height:1.45; font-weight:700; margin:0 0 14pt; padding-top:7pt; border-top:3pt solid #5caaa9; break-before:page; break-after:avoid; bookmark-level:1; string-set:chapter attr(data-short); }
h3 { color:#76cec9; font-size:13.5pt; line-height:1.5; margin:17pt 0 7pt; break-after:avoid; bookmark-level:2; }
h4 { color:#e4edf4; font-size:10.8pt; line-height:1.55; margin:11pt 0 5pt; break-after:avoid; bookmark-level:none; }
p { margin:0 0 8pt; orphans:3; widows:3; }
a { color:#8ad6e8; text-decoration:none; overflow-wrap:anywhere; }
strong { color:#f0f5fa; }
code { font-family:"DejaVu Sans Mono", "Noto Sans CJK SC", monospace; font-size:.88em; overflow-wrap:anywhere; color:#c3e4e9; }
pre { background:#0c131e; border-left:2pt solid #3f6d7b; padding:10pt 11pt; margin:9pt 0 12pt; white-space:pre-wrap; overflow-wrap:anywhere; tab-size:4; line-height:1.55; font-size:8.1pt; }
pre code { font-size:1em; }
table { width:100%; border-collapse:collapse; table-layout:fixed; margin:10pt 0 13pt; font-size:9.1pt; line-height:1.55; }
thead { display:table-header-group; }
th { background:#223b4b; color:#b9e6e3; text-align:left; font-weight:700; }
td,th { padding:7pt; border-bottom:.5pt solid #314654; vertical-align:top; overflow-wrap:anywhere; word-break:normal; }
tr { break-inside:avoid; }
tbody tr:nth-child(even) { background:#162332; }
blockquote { margin:9pt 0; padding:9pt 12pt; background:#18303d; border-left:3pt solid #66c5c0; }
ul,ol { padding-left:19pt; margin:7pt 0 11pt; }
li { margin:0 0 5pt; }
figure { margin:12pt 0 16pt; padding:10pt; background:#142334; break-inside:avoid; border:.5pt solid #2d4959; }
figure svg { width:100%; height:auto; display:block; }
figcaption { font-size:8.5pt; line-height:1.55; color:#93b2c3; margin-top:7pt; }
.toc h2 { border-top:0; }
.toc-group { color:#7ccfca; font-size:10pt; margin:13pt 0 5pt; font-weight:700; break-after:avoid; }
.toc p { margin:0; }
.toc a { display:block; color:#dce6ee; font-size:10pt; line-height:1.8; padding:3pt 0; border-bottom:.4pt solid #263c4b; }
.toc a::after { content:target-counter(attr(href), page); float:right; color:#80b8bd; }
.ref { font-size:8pt; }
'''

def diagram(name):
    """Small, exact SVG figures. Node tuples: x,y,w,h,[lines]."""
    specs = {
      'aeron': (720,250, [
        (15,30,190,55,['Publication','offer / tryClaim']),
        (265,30,190,55,['Shared term log','IPC payload path']),
        (515,30,190,55,['Subscriber','poll / sub-position']),
        (265,165,190,55,['Media Driver','control / UDP agents'])],
        [(0,1,'publish'),(1,2,'read'),(1,3,'UDP'),(3,2,'remote image')],
        'Aeron：IPC 共享 term log；UDP 通过 driver/network 接入远端 image。Driver 同时承担控制与生命周期。'),
      'archive': (720,270,[
        (15,25,190,55,['Publisher','authoritative stream']),
        (265,25,190,55,['Live consumer','independent cursor']),
        (15,145,190,55,['Archive recorder','recording position']),
        (265,145,190,55,['Segment + catalog','sync policy']),
        (515,145,190,55,['Replay consumer','snapshot + suffix'])],
        [(0,1,'live'),(0,2,'record'),(2,3,'write'),(3,4,'replay')],
        'Archive 增加可定位历史；recording、durability 和业务 commit 需分别定义。'),
      'cluster':(720,310,[
        (15,30,190,55,['Client ingress','stable request ID']),
        (265,30,190,55,['Leader consensus','ordered log']),
        (515,30,190,55,['Followers','replicate + archive']),
        (265,160,190,55,['Committed prefix','quorum + term rules']),
        (265,245,190,45,['Deterministic service','state + effect intents'])],
        [(0,1,'offer'),(1,2,'replicate'),(2,3,'progress'),(1,3,'local'),(3,4,'apply')],
        'Cluster 保护权威日志和状态机顺序；外部 effect 仍需执行权限、稳定身份和核对。'),
      'dependency':(720,285,[
        (15,25,190,55,['Sequenced input','global identity']),
        (265,25,190,55,['D1 owner','versioned results']),
        (515,25,190,55,['D3 independent','separate progress']),
        (265,180,190,55,['D2 dependent','ordered join']),
        (515,180,190,55,['Commit frontier','same lineage'])],
        [(0,1,'route'),(0,2,'route'),(0,3,'direct input'),(1,3,'result + marker'),(4,3,'gate')],
        'D2 等待实际依赖、对应版本数据和提交边界；独立 D3 不构成它的全局 barrier。'),
      'checkpoint':(720,255,[
        (15,25,190,55,['Ordered barrier @V','input + dependencies']),
        (265,25,190,55,['Freeze state roots','cursor + in-flight']),
        (515,25,190,55,['Continue live V+1','COW / ownership']),
        (265,160,190,55,['Write + verify files','all required stages']),
        (515,160,190,55,['Publish manifest','durable recovery chain'])],
        [(0,1,'align'),(1,2,'resume'),(1,3,'async capture'),(3,4,'complete')],
        '快照发布是协议：文件完整和恢复依赖可靠以后，manifest 才能生效。'),
      'fencing':(720,260,[
        (15,25,190,55,['Old owner / epoch 7','paused then resumed']),
        (15,160,190,55,['New owner / epoch 8','valid authority']),
        (265,95,190,60,['Execution boundary','install + validate epoch']),
        (515,95,190,60,['Venue / resource','exclusive effect'])],
        [(0,2,'reject stale'),(1,2,'accept current'),(2,3,'send')],
        'Fencing 必须位于旧 owner 无法绕过的执行边界；仅本地 isLeader 检查不足。'),
      'architecture':(720,350,[
        (15,25,190,55,['Market data','A/B + recovery']),
        (265,25,190,55,['Pricing / Strategy','local state']),
        (515,25,190,55,['Gateway','validate + admission']),
        (265,155,190,65,['Authority','risk / intent / commit']),
        (515,155,190,65,['Fenced execution','venue / external service']),
        (265,285,190,45,['Trade facts / journal','replay + reconciliation']),
        (15,155,190,65,['Control plane','discovery / config / quota'])],
        [(0,1,'live'),(1,2,'state'),(2,3,'request'),(3,4,'intent'),(4,5,'result'),(5,3,'apply'),(6,3,'versions')],
        '参考架构：将可重建的数据面与权威承诺边界分开，独立配置 analytics 和历史分发。'),
      'subscription':(720,300,[
        (15,25,190,55,['REQUESTED','id + generation']),
        (265,25,190,55,['ROUTE_INSTALLED','transport interest']),
        (515,25,190,55,['SYNCHRONIZING','snapshot + suffix']),
        (515,180,190,55,['LIVE','contiguous + fresh']),
        (265,180,190,55,['RECOVERING','gap / new epoch']),
        (15,180,190,55,['CLOSED','callback fence'])],
        [(0,1,'install'),(1,2,'initialise'),(2,3,'ready'),(3,4,'gap'),(4,2,'resync'),(4,5,'cancel')],
        'Route 安装只完成传输兴趣；LIVE 与取消完成必须有应用级条件。图省略其他取消/失败转移。'),
      'lastlook':(720,260,[
        (15,25,190,55,['Pricing Engine','versioned state']),
        (265,25,190,55,['Gateway cache','epoch + freshness']),
        (515,25,190,55,['Last Look decision','record used version']),
        (15,160,190,55,['Snapshot / replay','consistent cut']),
        (265,160,190,55,['NOT_READY / STALE','reject / recover']),
        (515,160,190,55,['Risk authority','check-and-reserve'])],
        [(0,1,'stream'),(1,2,'local read'),(3,1,'initialise'),(1,4,'invalid'),(2,5,'shared change')],
        '提前分发只读数据可消除逐笔查询 RTT；有效性检查和共享风险承诺仍须明确。'),
      'commit':(720,290,[
        (15,25,190,55,['Client / FIX gateway','stable order identity']),
        (265,25,190,55,['Trade Capture DB','atomic outcome + dedup']),
        (515,25,190,55,['Execution Report','after reliable commit']),
        (15,180,190,55,['Timeout / Unknown','do not create new ID']),
        (265,180,190,55,['Authoritative status','pending / final outcome']),
        (515,180,190,55,['Outbox / recovery','risk + downstream effects'])],
        [(0,1,'submit'),(1,2,'reply'),(0,3,'lost response'),(3,4,'query'),(1,4,'read'),(1,5,'same transaction')],
        'LP 分析假设：DB 是客户成交权威。外部 hedge 或 DMA 先发生的事实需独立 venue 恢复。'),
      'grpc':(720,260,[
        (15,25,190,55,['Business owner','bounded requests']),
        (265,25,190,55,['gRPC runtime','channel / HTTP2 / TCP']),
        (515,25,190,55,['Remote authority','atomic business apply']),
        (265,170,190,55,['Completion adapter','ID + generation']),
        (15,170,190,55,['Owner result handling','commit / unknown'])],
        [(0,1,'submit'),(1,2,'RPC'),(2,3,'response'),(3,4,'owned result')],
        '异步 I/O 与状态 owner 分离。HTTP/2 stream、TCP 字节流和业务请求身份是不同层次。'),
    }
    w,h,nodes,edges,caption=specs[name]
    svg=[f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" role="img" aria-label="{html.escape(caption)}">',
      '<defs><marker id="arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="6" markerHeight="6" orient="auto-start-reverse"><path d="M 0 0 L 10 5 L 0 10 z" fill="#62b7bd"/></marker></defs>']
    for a,b,label in edges:
        x,y,nw,nh,_=nodes[a];xx,yy,bw,bh,_=nodes[b]
        ax,ay=x+nw/2,y+nh/2;bx,by=xx+bw/2,yy+bh/2
        if abs(bx-ax)>abs(by-ay)*1.4:
            ax=x+nw if bx>ax else x;bx=xx if bx>ax else xx+bw
        else:
            ay=y+nh if by>ay else y;by=yy if by>ay else yy+bh
        svg.append(f'<path d="M{ax},{ay} L{bx},{by}" stroke="#62b7bd" stroke-width="1.7" fill="none" marker-end="url(#arrow)"/>')
        lx,ly=(ax+bx)/2,(ay+by)/2-7
        svg.append(f'<text x="{lx}" y="{ly}" text-anchor="middle" font-family="Noto Sans CJK SC" font-size="11" fill="#a4c5d2">{html.escape(label)}</text>')
    for x,y,nw,nh,lines in nodes:
        svg.append(f'<rect x="{x}" y="{y}" width="{nw}" height="{nh}" rx="6" fill="#1a3546" stroke="#456c7f"/>')
        for i,line in enumerate(lines):
            ty=y+nh/2+(i-(len(lines)-1)/2)*18+5
            svg.append(f'<text x="{x+nw/2}" y="{ty}" text-anchor="middle" font-family="Noto Sans CJK SC" font-size="13" fill="#e1eff4">{html.escape(line)}</text>')
    svg.append('</svg>')
    return '<figure>'+''.join(svg)+'<figcaption>'+html.escape(caption)+'</figcaption></figure>'

def build(output=OUTPUT, html_output=None):
    source=SOURCE.read_text(encoding='utf-8')
    # References are in the source table; generate normal Markdown link definitions.
    refs={}
    for label,url in re.findall(r'^\| ([A-Z]\d+) \| \[[^\]]+\]\((https?://[^)]+)\)',source,re.M):refs[label]=url
    # Explicit anchors avoid Markdown interpreting adjacent [G2][G3] as
    # a single reference-style link and losing the second citation.
    def reference(match):
        label=match[1]
        if label not in refs:raise ValueError(f'Unknown reference {label}')
        return '<a class="ref" href="'+html.escape(refs[label],quote=True)+'">['+label+']</a>'
    source=re.sub(r'\[([A-Z]\d+)\](?!\()',reference,source)
    source=re.sub(r'^# HFT Middleware Architecture\n.*?(?=^## 阅读指南)', '',source, count=1, flags=re.S|re.M)
    body=markdown.markdown(source,extensions=['tables','fenced_code','sane_lists'],output_format='html')
    chapters=[]
    def heading(m):
        raw=m[1];plain=html.unescape(re.sub('<[^>]+>','',raw))
        ident='section-'+str(len(chapters)+1)
        short=plain if len(plain)<48 else plain[:46]+'…'
        chapters.append((ident,plain))
        return f'<h2 id="{ident}" data-short="{html.escape(short,quote=True)}">{raw}</h2>'
    body=re.sub(r'<h2>(.*?)</h2>',heading,body)
    body=re.sub(r'<p>\[FIGURE:([a-z]+)\]</p>',lambda m:diagram(m[1]),body)
    groups=[('PART 01 / 消息基础',1,5),('PART 02 / 低延迟中间件',6,11),('PART 03 / 企业消息系统',12,15),('PART 04 / 协议与编码',16,18),('PART 05 / 可靠分布式系统',19,23),('PART 06 / 系统设计与 RPC',24,28)]
    toc=['<div class="toc"><h2 data-short="CONTENTS">目录 / CONTENTS</h2>']
    for index,(label,start,end) in enumerate(groups):
        if index==3:toc.append('</div><div class="toc"><h2 data-short="CONTENTS">目录 / CONTENTS</h2>')
        toc.append('<div class="toc-group">'+label+'</div>')
        for ident,title in chapters:
            m=re.match(r'(\d+) \|',title)
            if m and start<=int(m[1])<=end:toc.append(f'<p><a href="#{ident}">{html.escape(title)}</a></p>')
    toc.append('<div class="toc-group">APPENDICES / 附录</div>')
    for ident,title in chapters:
        if title.startswith('附录'):toc.append(f'<p><a href="#{ident}">{html.escape(title)}</a></p>')
    toc.append('</div>')
    body=body.replace('<!-- CONTENTS -->',''.join(toc))
    cover='''<section class="cover"><div class="eyebrow">ENGINEERING HANDBOOK / THIRD EDITION</div><h1>HFT Middleware<br/>Architecture</h1><div class="cn">高频交易中间件与可靠交易架构</div><div class="subtitle">整合扩充版 · 28 章 / 4 个附录</div><div class="line"></div><p class="lead">从低延迟消息路径，到权威日志、风险占用、<br/>RPC、订阅恢复与分布式高可用。</p><p class="lead">机制 · 不变量 · 故障窗口 · 算例 · 面试 / OA</p><div class="meta">Dark edition · 中文说明 / English terminology<br/>Senior C++ · Market Access · OMS · Real-time Risk<br/>2026-12-15</div></section>'''
    document='<!doctype html><html lang="zh-CN"><head><meta charset="UTF-8"><title>HFT Middleware Architecture · 第三版</title><meta name="author" content="HFT Engineering Notes"><style>'+CSS+'</style></head><body>'+cover+body+'</body></html>'
    if '[FIGURE:' in document:raise ValueError('Unresolved figure')
    if html_output:Path(html_output).write_text(document,encoding='utf-8')
    HTML(string=document,base_url=str(ROOT)).write_pdf(str(output))
    print(f'Built {output} ({Path(output).stat().st_size:,} bytes)')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,default=OUTPUT)
    parser.add_argument('--html-output',type=Path)
    args=parser.parse_args()
    build(args.output,args.html_output)
