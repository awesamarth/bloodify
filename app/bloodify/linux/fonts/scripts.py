# Puts the scripts whose letters join or move (Hindi and the other Indian ones, Arabic, Hebrew, Thai) into our own fonts: the
# toolkit shapes a text with one font only. From Noto (OFL). scripts.py FONT WEIGHT, in place.
import sys,tempfile
from fontTools import subset,merge
from fontTools.ttLib import TTFont
from fontTools.ttLib.scaleUpem import scale_upem
dst,weight=sys.argv[1:3]; tmp=tempfile.mkdtemp(); base=TTFont(dst)
if 0x915 in base.getBestCmap(): sys.exit(f"{dst} has them already")
upm=base['head'].unitsPerEm; hh=base['hhea']; os2=base['OS/2']; keep={(t,k):getattr(base[t],k) for t,ks in (('hhea',('ascent','descent','lineGap')),('OS/2',('sTypoAscender','sTypoDescender','sTypoLineGap','usWinAscent','usWinDescent'))) for k in ks}
names=[n for n in base['name'].names]; seen=set(base.getBestCmap()); parts=[dst]
for n in "Devanagari Bengali Tamil Telugu Gujarati Gurmukhi Kannada Malayalam Oriya Arabic Hebrew Thai".split():
    f=TTFont(f"/usr/share/fonts/truetype/noto/NotoSans{n}-{weight}.ttf"); want={u for u in f.getBestCmap() if u>0x24f and u not in seen}; seen|=want
    if n=="Arabic": want={u for u in want if u<0x800}
    o=subset.Options(); o.layout_features=['*']; o.hinting=False; o.glyph_names=False; o.drop_tables+=['STAT','MATH','BASE']
    s=subset.Subsetter(o); s.populate(unicodes=want); s.subset(f)
    if f['head'].unitsPerEm!=upm: scale_upem(f,upm)
    p=f"{tmp}/{n}.ttf"; f.save(p); parts.append(p)
mo=merge.Options(); mo.drop_tables=['STAT','BASE','MATH','gasp','fpgm','prep','cvt ','vhea','vmtx','DSIG','HVAR','MVAR','avar']
f=merge.Merger(mo).merge(parts)
for (t,k),v in keep.items(): setattr(f[t],k,v)
f['name'].names=names; f.save(dst); print(dst,f['maxp'].numGlyphs)
