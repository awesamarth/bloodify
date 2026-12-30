# Makes world.ttf, the one font the toolkit takes letters from that Geist has not: Indian scripts, Arabic, Hebrew, Thai,
# Japanese, Chinese, Korean and symbols, all from Noto (OFL). world.py OUT; needs Debian's fonts-noto-core and -cjk.
import sys,os,tempfile
from fontTools import subset,merge
from fontTools.ttLib import TTFont,TTCollection,newTable
from fontTools.ttLib.scaleUpem import scale_upem
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
N="/usr/share/fonts/truetype/noto/Noto%s-Regular.ttf"; tmp=tempfile.mkdtemp(); parts=[]; seen=set()
def cut(f,want):
    o=subset.Options(); o.layout_features=['*']; o.name_IDs=[1,2,4,6]; o.notdef_outline=True; o.hinting=False; o.glyph_names=False; o.drop_tables+=['MATH','BASE','STAT','vhea','vmtx','VORG','GDEF_'] ; o.layout_closure=True
    s=subset.Subsetter(o); s.populate(unicodes=want); s.subset(f)
def keep(f,name):
    if f['head'].unitsPerEm!=1000: scale_upem(f,1000)
    p=f"{tmp}/{name}.ttf"; f.save(p); parts.append(p)
for n in "Sans SansDevanagari SansBengali SansTamil SansTelugu SansGujarati SansGurmukhi SansKannada SansMalayalam SansOriya SansArabic SansHebrew SansThai SansSymbols SansSymbols2 SansMath".split():
    f=TTFont(N%n); want=set(f.getBestCmap())-seen
    if n!="Sans": want={u for u in want if u>0x24f or u in ()}
    if n in("SansSymbols","SansSymbols2","SansMath"): want={u for u in want if 0x2000<=u<0x2c00}
    seen|=want; cut(f,want|{0x20} if n=="Sans" else want); keep(f,n); print(n,len(want),flush=True)
def enc(c,sets):
    for e in sets:
        try:
            b=c.encode(e)
            if e=="gb2312" and len(b)==2 and b[0]<0xd8: return True
            if e=="shift_jis" and len(b)==2: return True
            if e=="euc_kr" and len(b)==2 and 0xAC00<=ord(c)<=0xD7A3: return True
        except UnicodeError: pass
    return False
c=TTCollection("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc").fonts[0]
want={u for u in c.getBestCmap() if u not in seen and (0x3000<=u<0x3100 or 0xff00<=u<0xfff0 or enc(chr(u),("shift_jis","gb2312","euc_kr")))}
print("cjk",len(want),flush=True)
o=subset.Options(); o.layout_features=[]; o.hinting=False; o.glyph_names=False; o.drop_tables+=['GSUB','GPOS','BASE','VORG','vhea','vmtx']; o.name_IDs=[1,2,4,6]
s=subset.Subsetter(o); s.populate(unicodes=want); s.subset(c)
gs=c.getGlyphSet(); order=c.getGlyphOrder(); g={}
for n in order:
    p=TTGlyphPen(gs); gs[n].draw(Cu2QuPen(p,1.0,reverse_direction=True)); g[n]=p.glyph()
c['loca']=newTable('loca'); gl=c['glyf']=newTable('glyf'); gl.glyphOrder=order; gl.glyphs=g
m=c['maxp']; m.tableVersion=0x00010000
for k in "maxZones maxTwilightPoints maxStorage maxFunctionDefs maxInstructionDefs maxStackElements maxSizeOfInstructions maxComponentElements maxPoints maxContours maxCompositePoints maxCompositeContours maxComponentDepth".split(): setattr(m,k,1 if k=="maxZones" else 0)
for n in order: gl[n].recalcBounds(gl); c['hmtx'][n]=(c['hmtx'][n][0],getattr(gl[n],'xMin',0) or 0)
c['post'].formatType=3.0; c.sfntVersion="\0\1\0\0"
for t in('CFF ','VORG'):
    if t in c: del c[t]
keep(c,"cjk")
mo=merge.Options(); mo.drop_tables=['vhea','vmtx','MATH','STAT','BASE']
f=merge.Merger(mo).merge(parts)
for i,v in ((1,"Bloodify World"),(2,"Regular"),(4,"Bloodify World"),(6,"BloodifyWorld")): f['name'].setName(v,i,3,1,0x409)
f.save(sys.argv[1]); print(f['maxp'].numGlyphs,os.path.getsize(sys.argv[1]))
