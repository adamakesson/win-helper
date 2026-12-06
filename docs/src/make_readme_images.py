# Draws the README images in docs/ from the app's icons, the way Win-Helper draws its device
# tray icons. Needs Pillow. Usage: python3 docs/src/make_readme_images.py [path to Inter-Regular.otf]
import sys
from PIL import Image, ImageDraw, ImageFont
import os
R=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..') + os.sep
S=32
def load(name):
    im=Image.open(R+name); im.size=(S,S); return im.convert('RGBA')
def device(name, level, light):
    im=load(name.replace('dark','light') if light else name)
    if level is None: return im
    px=im.load()
    # up one row
    out=Image.new('RGBA',(S,S),(0,0,0,0)); out.paste(im.crop((0,1,S,S)),(0,0)); px=out.load()
    color=(0xE8,0x11,0x23) if level<=10 else (0xFF,0xB9,0x00) if level<=20 else (0,0,0) if light else (255,255,255)
    if level<=20:
        for y in range(S):
            for x in range(S):
                r,g,b,a=px[x,y]
                if a: px[x,y]=color+(a,)
    last=S-1
    while last>0 and not any(px[x,last][3] for x in range(S)): last-=1
    d=max(1,S-2-last)
    while d>1 and 5*d+4*max(d//2,1)>S-2: d-=1
    gap=max(d//2,1); total=5*d+4*gap; x0=(S-total)//2
    full=level//20; rest=level-full*20
    for i in range(5):
        if i<full or (i==full and rest>10): c=color+(255,)
        elif i==full and rest>0: c=color+(128,)
        else: continue
        for y in range(S-d,S):
            for x in range(x0+i*(d+gap),x0+i*(d+gap)+d): px[x,y]=c
    return out
Z=3; CELL=150
font=ImageFont.truetype(sys.argv[1] if len(sys.argv) > 1 else 'Inter-Regular.otf',22)
items=[('audio-dark.ico',100,'100%'),('audio-dark.ico',50,'50%'),('audio-dark.ico',20,'20%'),('audio-dark.ico',10,'10%'),('gamepad-dark.ico',50,'50%')]
for light in (False,):  # the dark taskbar version
    bg=(243,243,243) if light else (32,32,32); fg=(30,30,30) if light else (230,230,230)
    img=Image.new('RGB',(CELL*len(items),S*Z+80),bg); dr=ImageDraw.Draw(img)
    for i,(n,l,t) in enumerate(items):
        ic=device(n,l,light).resize((S*Z,S*Z),Image.NEAREST)
        x=i*CELL+(CELL-S*Z)//2; img.paste(ic,(x,18),ic)
        w=dr.textlength(t,font=font); dr.text((i*CELL+(CELL-w)/2,S*Z+34),t,fill=fg,font=font)
    img.save(R + 'docs/device-tray-icons-%s.png'%('light' if light else 'dark'))
pl=Image.open(R+'plex.ico'); pl.size=(128,128); pl.convert('RGBA').save(R + 'docs/plex-icon.png')
