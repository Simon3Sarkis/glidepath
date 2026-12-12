# Unreal Engine 5 D3D12 root signature rule (FD3D12RootSignatureDesc, resource binding tier 3), from shader PSV0 bindings
import struct
VORDER=['PS','VS','GS','MS','AS','ALL']
def psv0(dx):
    cnt=struct.unpack_from('<I',dx,28)[0]
    for i in range(cnt):
        off=struct.unpack_from('<I',dx,32+4*i)[0]
        if dx[off:off+4]!=b'PSV0': continue
        sz=struct.unpack_from('<I',dx,off+4)[0]; d=dx[off+8:off+8+sz]
        rti=struct.unpack_from('<I',d,0)[0]; q=4+rti
        if q+4>len(d): return []
        rc=struct.unpack_from('<I',d,q)[0]; q+=4
        if not rc: return []
        es=struct.unpack_from('<I',d,q)[0]; q+=4
        return [struct.unpack_from('<4I',d,q+k*es) for k in range(rc)]
    return []
def counts(dx):
    srv=smp=uav=0; cb=0; rc=False
    for t,space,lo,hi in psv0(dx):
        if t==2 and space==3: rc=True; continue      # UE root constants (b0, space3)
        if space!=0: continue                         # 1000 = static samplers, 999 = engine-internal
        n=(hi-lo+1) if hi!=0xFFFFFFFF else 1
        if t==1: smp=max(smp,hi+1)
        elif t==2: cb=max(cb,hi+1)
        elif 3<=t<=5: srv=max(srv,hi+1)
        elif 6<=t<=9: uav=max(uav,hi+1)
    return srv,smp,uav,cb,rc
def expected(stages, has_ia, max_root_cbvs=16):
    """stages: {'VS': dxil, 'PS': dxil, ...} -> (flags, params) in rts.parse form (without statics)"""
    vis={}
    for st,dx in stages.items():
        v='ALL' if st=='CS' else st
        vis[v]=counts(dx)
    params=[]
    for v in VORDER:
        if v not in vis: continue
        srv,smp,uav,cb,_=vis[v]
        if srv: params.append(('TABLE',v,(('SRV',64,0,0,5),)))
        if cb>max_root_cbvs: params.append(('TABLE',v,(('CBV',cb-max_root_cbvs,max_root_cbvs,0,None),)))
        if smp: params.append(('TABLE',v,(('SMP',32,0,0,1),)))
        if uav: params.append(('TABLE',v,(('UAV',16,0,0,3),)))
    for v in VORDER:
        if v not in vis: continue
        for r in range(min(vis[v][3],max_root_cbvs)): params.append(('CBV',v,(r,0,8)))
    if any(x[4] for x in vis.values()): params.append(('CONST','ALL',(0,3,4)))
    flags=0x1 if ('VS' in stages) else 0
    used=lambda v: v in vis and any(vis[v][:4])
    for v,bit in (('VS',0x2),('PS',0x20),('GS',0x10),('AS',0x100),('MS',0x200)):
        if not used(v): flags|=bit
    return flags,params
