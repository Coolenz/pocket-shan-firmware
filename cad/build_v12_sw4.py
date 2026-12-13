"""V12 top-tab-fit 2L, single moving cap with an offset guided stem.
Run with FreeCAD 1.1 Python and the same manifold3d wheel as the V12 macros.
Units mm, +Y into the case, Z upwards. Keeps user's existing original model untouched.
"""
from pathlib import Path
import os, sys, json
import numpy as np
import FreeCAD as App, Mesh, Part
sys.path.insert(0,os.environ.get("LIUKANSHAN_MESH_LIBRARY",str(Path(os.environ["LOCALAPPDATA"])/"FreeCAD"/"cad-python")))
from manifold3d import Manifold as M, Mesh64
source=Path(__file__).resolve().parent
out=source/'v12_nose'
out.mkdir(exist_ok=True)
doc=App.openDocument(str(source/'v12_pcb_top_tab_fit'/'Liukanshan_V12_PCB_TopTab_Fit.FCStd'))
doc.Label='口袋山 V12 · SW4 鼻键与凸字形主板'
def solid(obj):
    pts,tris=obj.Mesh.Topology
    v=np.array([tuple(p) for p in pts],dtype=np.float64)
    t=np.array(tris,dtype=np.uint64)
    obj=M(Mesh64(v,t))
    assert not obj.is_empty() and obj.volume()>0, (obj.status(),obj.volume())
    return obj
def cub(a,b,c,d,e,f):
    return M.cube((b-a,d-c,f-e)).translate((a,c,e))
def shaft(x,z,r,y0,y1):
    return M.cylinder(y1-y0,r,circular_segments=72).rotate((-90,0,0)).translate((x,y0,z))
def toMesh(s):
    m=s.to_mesh64()
    return Mesh.Mesh([[tuple(v) for v in face] for face in m.vert_properties[m.tri_verts]])
def add(name,label,m,group,save=False):
    obj=doc.addObject('Mesh::Feature',name)
    obj.Label=label
    obj.Mesh=toMesh(m)
    group.addObject(obj)
    if save:
        obj.Mesh.write(str(out/(name+'.stl')))
        check=Mesh.Mesh(str(out/(name+'.stl')))
        assert check.isSolid() and len(m.decompose())==1,(name,check.isSolid(),len(m.decompose()))
    return obj
def group(name,label):
    a=doc.addObject("App::DocumentObjectGroup",name)
    a.Label=label
    return a
S=group('GuidedNose','鼻键 · 两件打印件')
P=group('SW4','SW4 · 触点和安装参考')
C=group('Clearance','核对用 · 器件与同轴线包络')
front,nose,rear,belly=[solid(o)for o in (doc.FrontShell,doc.NoseCap,doc.RearShell,doc.BellyInsert)]
board=doc.PCB.Shape.BoundBox
assert abs(board.YMin-.23)<.001 and abs(board.ZMin-6.3)<.001
cap_back=doc.NoseCap.Mesh.BoundBox.YMax
assert abs(cap_back+16.610838)<.002
zb=board.ZMin+46.80
nose_z=46.80
pcb_y=board.YMin
height=2.0
gap=.2
stop=.42
stem_end=pcb_y-height-gap
stem=cub(-2.60,2.60,cap_back-.32,-11.62,nose_z-1.6,zb+1.58)
stem+=shaft(0,nose_z,2.60,cap_back-.28,-11.62)
stem+=cub(-5.70,5.70,-12.20,-3.70,zb-1.60,zb+1.60)
stem+=shaft(0,zb,.86,-3.90,stem_end)
for x in [-5.05,5.05]:
    stem+=cub(x-.65,x+.65,-3.90,pcb_y-stop,zb-1.32,zb+1.32)
moving=nose+stem
guide=cub(-7.35,7.35,-10.88,-4.10,zb-2.80,zb+2.80)-cub(-5.94,5.94,-11.40,-3.80,zb-1.84,zb+1.84)
tape=M()
for x in [-7.47,7.47]:
    guide+=cub(x-1.48,x+1.48,-5.6,pcb_y-.15,zb-2.8,zb+2.8)
    tape+=cub(x-1.40,x+1.40,pcb_y-.15,pcb_y,zb-2.7,zb+2.7)
sw=cub(-1.95,1.95,pcb_y-1.28,pcb_y,zb-1.5,zb+1.5)
for x in [-2.15,2.15]:sw+=cub(x-.55,x+.55,pcb_y-.20,pcb_y,zb-.87,zb+.87)
def plunger(d):return shaft(0,zb,.93,pcb_y-height+max(0,d-gap),pcb_y-1.27)
u1=cub(-17.6,2.15,pcb_y-3.50,pcb_y,29.35,49.54)
mic=cub(3.10,6.55,pcb_y-1.85,pcb_y,44.85,48.55)
c6=cub(4.83,6.90,pcb_y-.9,pcb_y,48.8,50.0)
coax=shaft(-1.60,46.95,2.15,pcb_y-6.20,pcb_y)
coax+=cub(-16.2,-1.6,pcb_y-6.10,pcb_y-4.4,46.15,47.75)
# Test actual copper via projections against the board contact faces. Contacts must sit on bare mask.
via_xy=[(790*.0254-23.6,zb),(1078*.0254-23.6,zb)]
for x,z in via_xy:assert 4.4-abs(x)>.305+.10
fixed={"front":front,"rear":rear,"belly":belly,"guide":guide,"adhesive":tape,"U1":u1,"mic":mic,"C6":c6,"coax":coax,"switch body":sw}
metrics={"cap_z":nose_z,"pcb_front_y":pcb_y,"switch_z":zb,"switch_xy_mm":[23.6,zb-board.ZMin],"gap_mm":gap,"hard_stop_mm":stop,"stroke_budget":stop-gap,"max_interference_mm3":{}}
def check(label,left,right):
    value=max(0.,(left^right).volume())
    metrics["max_interference_mm3"][label]=max(metrics["max_interference_mm3"].get(label,0),round(value,6))
    assert value<.001,(label,value)
for label,s in fixed.items():
    if label!='guide':check('guide-'+label,guide,s)
for d in np.linspace(0,stop,15):
    shifted=moving.translate((0,float(d),0))
    for label,s in fixed.items():check('cap-'+label,shifted,s)
    check("button-contact",shifted,plunger(d))
    assert shifted.bounding_box()[4]<=pcb_y+.0001
for d in np.linspace(0,28,10):
    check("cover-open",moving,rear.translate((0,float(d),0)))
    check("pcb-removal",moving,(guide+sw+plunger(0)+coax+u1+mic+c6).translate((0,float(d),0)))
print('Geometry verified',metrics,flush=True)
doc.removeObject('NoseCap')
add('NoseCapSW4','鼻帽与偏置推杆 · 整件替换',moving,S,True)
add('NoseGuide','直线导套 · PCB 正面粘贴',guide,S,True)
add('Tape','两条 0.15 mm 双面胶',tape,P)
add('SW4Base','SW4 · TS-1088-AR02016',sw,P)
add('SW4Plunger','SW4 · 活动头参考',plunger(0),P)
for key,s in [('ESP32S3',u1),('U2',mic),('C6',c6),('CoaxLeft',coax)]:add(key,key+' · 限界',s,C)
doc.recompute()
doc.saveAs(str(out/'V12_SW4.FCStd'))
(out/'fit.json').write_text(json.dumps(metrics,indent=2),encoding='utf-8')
print("wrote",out,flush=True)

# Allow the assembled switch height to differ from its nominal 2.00 mm.
# Variant names indicate installed height, not an amount to add to the tip.
def tip_variants():
    variant_dir=out/'按实测高度选配'
    variant_dir.mkdir(exist_ok=True)
    samples={}
    for test_h in [1.90,1.95,2.05,2.10]:
        delta=height-test_h
        if delta>0:
            trial=moving+shaft(0,zb,.86,stem_end-.2,stem_end+delta)
        else:
            trial=moving-cub(-1.1,1.1,stem_end+delta,stem_end+1.,zb-1.1,zb+1.1)
        assert len(trial.decompose())==1
        errors=[]
        for d in np.linspace(0,stop,15):
            cap=trial.translate((0,float(d),0))
            head=shaft(0,zb,.93,pcb_y-test_h+max(0,d-gap),pcb_y-1.27)
            errors.extend(max(0.,(cap^s).volume()) for s in [head,sw,guide,coax])
            assert cap.bounding_box()[4]<=pcb_y+.0001
        assert max(errors)<1e-3
        name=f'NoseCapSW4_H{test_h:.2f}.stl'
        mesh=toMesh(trial)
        mesh.write(str(variant_dir/name))
        assert Mesh.Mesh(str(variant_dir/name)).isSolid()
        samples[name]=dict(height_mm=test_h,length_delta_mm=round(delta,2),max_overlap_mm3=round(max(errors),6))
    (variant_dir/'fit.json').write_text(json.dumps(samples,indent=2),encoding='utf-8')
tip_variants()
