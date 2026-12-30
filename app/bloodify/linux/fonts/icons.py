# Makes app/bloodify/fonts/icons.ttf from Phosphor (MIT): each sign the app asks for, by its SF Symbols name.
import sys,re,json
from fontTools.ttLib import TTFont
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.recordingPen import DecomposingRecordingPen
src,dst,blood=sys.argv[1:4]
M={"play.fill":"F:play","pause.fill":"F:pause","folder.fill":"F:folder","chevron.right":"caret-right","quote.bubble":"chat-text","plus.circle":"plus-circle","minus.circle":"minus-circle","heart.fill":"F:heart","wifi.slash":"wifi-slash","text.append":"list-plus","speaker.wave.2.fill":"F:speaker-high","speaker.slash.fill":"F:speaker-slash","sparkles.tv":"sparkle","sidebar.left":"sidebar-simple","play.square":"playlist","pin.fill":"F:push-pin","line.3.horizontal":"list","house.fill":"F:house","forward.fill":"F:skip-forward","folder.badge.plus":"folder-plus","dot.radiowaves.left.and.right":"broadcast","chevron.left":"caret-left","checkmark.circle.fill":"F:check-circle","backward.fill":"F:skip-back","arrow.up.left.and.arrow.down.right":"arrows-out","xmark.circle.fill":"F:x-circle","text.line.first.and.arrowtriangle.forward":"queue","text.badge.plus":"list-plus","square.stack":"stack","square.grid.3x3":"grid-nine","square.grid.2x2":"squares-four","speaker.wave.1.fill":"F:speaker-low","slider.vertical.3":"faders","slider.horizontal.3":"sliders-horizontal","repeat.1":"repeat-once","plus.magnifyingglass":"magnifying-glass-plus","pin.slash":"push-pin-slash","music.note.list":"music-notes","music.note.house.fill":"F:vinyl-record","music.note":"music-note","minus.magnifyingglass":"magnifying-glass-minus","list.bullet":"list-bullets","info.circle":"info","heart.slash":"heart-break","gearshape.fill":"F:gear","exclamationmark.triangle.fill":"F:warning","exclamationmark.circle":"warning-circle","clock.arrow.circlepath":"clock-counter-clockwise","chevron.down":"caret-down","chevron.up":"caret-up","arrow.uturn.backward":"arrow-u-up-left","checkmark":"check","circle":"circle","clock":"clock","command":"command","ellipsis":"dots-three","folder":"folder","heart":"heart","keyboard":"keyboard","link":"link","magnifyingglass":"magnifying-glass","pencil":"pencil-simple","person":"user","plus":"plus","repeat":"repeat","shuffle":"shuffle","trash":"trash","waveform":"waveform","xmark":"x","ellipsis.circle":"dots-three-circle","minus":"minus","mic":"microphone","desktopcomputer":"desktop"}
fonts={k:(TTFont(f"{src}/{d}/{n}"),open(f"{src}/{d}/style.css").read(),c) for k,d,n,c in (("R","bold","Phosphor-Bold.ttf","ph-bold"),("F","fill","Phosphor-Fill.ttf","ph-fill"))}
glyphs={".notdef":TTGlyphPen(None).glyph()};cmap={};adv={".notdef":(1024,0)};order=[".notdef"];rows=[]
for i,(sf,ph) in enumerate(sorted(M.items())):
    k,name=("F",ph[2:]) if ph.startswith("F:") else ("R",ph)
    f,css,c=fonts[k]
    m=re.search(r'\.%s\.ph-%s:before \{\s*content: "\\([0-9a-f]+)"'%(c,re.escape(name)),css)
    if not m: sys.exit(f"no {ph}")
    g=f.getBestCmap()[int(m[1],16)]; gs=f.getGlyphSet()
    pen=TTGlyphPen(None); r=DecomposingRecordingPen(gs); gs[g].draw(r); r.replay(pen)
    n=f"i{i}"; order.append(n); glyphs[n]=pen.glyph(); adv[n]=(gs[g].width,0); cmap[0xE000+i]=n
    rows.append(f'        "{sf}" => "\\u{{{0xE000+i:x}}}"')
upm=fonts["R"][0]["head"].unitsPerEm; assert upm==fonts["F"][0]["head"].unitsPerEm
fb=FontBuilder(upm,isTTF=True); fb.setupGlyphOrder(order); fb.setupCharacterMap(cmap); fb.setupGlyf(glyphs)
gl=fb.font["glyf"]
for n in order: gl[n].recalcBounds(gl)
fb.setupHorizontalMetrics({n:(adv[n][0],getattr(gl[n],"xMin",0) or 0) for n in order})
h=fonts["R"][0]["hhea"]; print("upm",upm,"asc",h.ascent,"desc",h.descent)
fb.setupHorizontalHeader(ascent=h.ascent,descent=h.descent); fb.setupOS2(sTypoAscender=h.ascent,sTypoDescender=h.descent,usWinAscent=h.ascent,usWinDescent=abs(h.descent))
fb.setupNameTable({"familyName":"Bloodify Icons","styleName":"Regular","psName":"BloodifyIcons"}); fb.setupPost(); fb.save(dst)
open(blood,"w").write('''/// The signs, which macOS has and Linux has not: a font of our own (`fonts/icons.ttf`, from Phosphor), by the names that
/// SF Symbols gives them. Made by `fonts/icons.py`.
namespace bloodify

/// The letter that draws `name`; "" for one the font has not.
fn sign_of(name: str) -> str {
    match name {
'''+"\n".join(rows)+'\n        _ => ""\n    }\n}\n')
