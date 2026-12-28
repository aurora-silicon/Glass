/* SPDX-License-Identifier: MIT */
static ID3D11Texture2D texture;static UINT last_misc;static TRITON_VK_INTEROP_DEVICE1 interop;
static ULONG release_interop(TRITON_VK_INTEROP_DEVICE1*d){assert(d==&interop);return 1;}
static HRESULT import_effect(TRITON_VK_INTEROP_DEVICE1*d,const D3D11_TEXTURE2D_DESC1*x,UINT allocation,ID3D11Texture2D**out){assert(d==&interop&&allocation==0x123);import_calls++;last_misc=x->MiscFlags;assert(x->Width==2560&&x->Height==1664&&x->CPUAccessFlags==0);assert(!(x->MiscFlags&(D3D11_RESOURCE_MISC_SHARED_NTHANDLE|D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)));texture.bo=agx_d3dkmt_bo_import_local(&dev,allocation,sizeof(canonical),"model backend");assert(texture.bo);texture.refs=1;*out=&texture;return fault==5?E_FAIL:S_OK;}
static const TRITON_VK_INTEROP_DEVICE1_VTBL iv={.Release=release_interop,.CreateTexture2DFromD3DKMTAllocation=import_effect};
static HRESULT ID3D11Device1_QueryInterface(ID3D11Device1*d,REFIID iid,void**out){(void)d;assert(iid==&TRITON_IID_IDXGIVkInteropDevice1);interop.lpVtbl=&iv;*out=&interop;return S_OK;}
static void ID3D11Resource_Release(ID3D11Resource*t){assert(t==&texture&&t->refs==1);texture_releases++;d3dkmt_bo_free(&dev,t->bo->handle);memset(t->bo,0,sizeof(*t->bo));t->bo=NULL;t->refs=0;}
static void init(PTRITON_DEVICE d,ID3D11Device1*backend){assert(!allocation_live);memset(&ws,0,sizeof(ws));agx_d3dkmt_pool_init(&ws.pool);ws.device=0x999;ws.fns.Lock2=lock_effect;ws.fns.DestroyAllocation2=destroy_effect;*backend=(ID3D11Device1){.refs=1};*d=(TRITON_DEVICE){.pDev1=backend,.hRTDevice={(void*)0x11},.KTCallbacks={allocate_effect,deallocate_effect}};consumer_closes=raw_destroy=lock_calls=import_calls=fallback_calls=measure_calls=texture_releases=0;last_misc=0;bridge=true;fault=0;memset(canonical,0x5a,sizeof(canonical));}
static void one(int mode){TRITON_DEVICE d;ID3D11Device1 backend;init(&d,&backend);UINT km=0,allocation=0;uint64_t packed=0;assert(agxw_standard_desc_pack(2560,1664,21,&packed)==0);assert(tritonAllocateDirectScanout(&d,(D3D10DDI_HRTRESOURCE){(void*)0x22},sizeof(canonical),packed,0,FALSE,&km,&allocation)==S_OK);check(km==0x456&&allocation==0x123,"actual AllocateCb returns one authoritative primary allocation");
 struct agxw_alloc_private opened=owner_private;fault=mode;
 if(mode==6)opened.flags&=~AGXW_ALLOC_NO_CPU_MAP;
 if(mode==7)opened.size-=65536;
 if(mode==8)bridge=false;
 if(mode==9)opened.flags|=AGXW_ALLOC_WRITEBACK;
 if(mode==10)opened.align_log2=14;
 if(mode==11){opened.flags=AGXW_ALLOC_SHAREABLE;owner_private.flags=AGXW_ALLOC_SHAREABLE;}
 if(mode==12)assert(agxw_standard_desc_pack(2560,1664,32,&opened.reserved)==0);
 if(mode>=13){opened.flags=AGXW_ALLOC_PRIMARY|AGXW_ALLOC_SHAREABLE;
  if(mode==14)opened.flags|=AGXW_ALLOC_PITCH_ALIGN128;
  if(mode==15)opened.flags|=AGXW_ALLOC_WRITEBACK;
  if(mode==16)opened.flags|=AGXW_ALLOC_NO_CPU_MAP;
  if(mode==17)opened.size-=65536;
  if(mode==18)bridge=false;
  owner_private=opened;
  if(mode==19)fault=1;
  if(mode==20){
   /* Reserved until the KMD validates tight layouts, even at aligned widths. */
   opened.flags|=AGXW_ALLOC_LINEAR_TIGHT;
   owner_private=opened;
   check(agxw_alloc_private_validate(&opened,sizeof(opened))!=0,
         "the contract rejects the reserved tight layout");
  }
 }
 D3DDDI_OPENALLOCATIONINFO2 info={allocation,&opened,sizeof(opened)};D3D10DDIARG_OPENRESOURCE args={1,&info,{km}};TRITON_RESOURCE r={0};tritonOpenResourceNow((D3D10DDI_HDEVICE){&d},&args,(D3D10DDI_HRESOURCE){&r},(D3D10DDI_HRTRESOURCE){(void*)0x33});
 bool healthy=mode==0||mode==11||mode==13||mode==14;check(healthy?d.error==0&&r.pResource!=NULL:d.error<0&&r.pResource==NULL,"actual OpenResource admits only complete matching primary layout");check(fallback_calls==0,"no alternate resource/NT donor on primary refusal");
 if(mode==20)check(d.error==DXGI_ERROR_UNSUPPORTED && import_calls==0,
                   "reserved layout is rejected before backend import");
 if(healthy){check(r.hKMAllocation==allocation&&r.hKMResource==km&&!r.OwnsKmResource&&r.HoldsDeviceRef&&backend.refs==2,"opened texture borrows the same runtime allocation and retains its device");struct agx_bo*b=texture.bo;check(b->uapi_handle==allocation&&canonical[0]==0x5a&&canonical[sizeof(canonical)-1]==0x5a,"import retains canonical backing identity and bytes");
  if(mode==0){check((last_misc&TRITON_D3D11_MISC_LINEAR_EXPORT)&&r.IsLinearScanout&&r.ScanoutRowPitch==10240&&r.PresentAllocationSize==sizeof(canonical),"linear role and measured geometry survive real OpenResource entry");d3dkmt_bo_mmap(&dev,b,NULL,b->size);check(!b->_map&&lock_calls==0&&errno==EACCES,"validated NO_CPU_MAP refuses before runtime Lock2");struct agx_bo missing=*b;missing.handle=0;errno=0;d3dkmt_bo_mmap(&dev,&missing,NULL,missing.size);check(!missing._map&&lock_calls==0&&errno==EINVAL,"missing BO pool identity cannot authorize Lock2");struct agx_bo wrong=*b;wrong.uapi_handle++;errno=0;d3dkmt_bo_mmap(&dev,&wrong,NULL,wrong.size);check(!wrong._map&&lock_calls==0&&errno==EINVAL,"mismatched BO allocation cannot authorize Lock2");}
  else if(mode==13||mode==14){check((last_misc&TRITON_D3D11_MISC_LINEAR_EXPORT)&&r.IsLinearScanout&&r.ScanoutRowPitch==10240&&r.PresentAllocationSize==sizeof(canonical),"standard CPU-visible primary preserves measured linear layout");d3dkmt_bo_mmap(&dev,b,NULL,b->size);check(b->_map==canonical&&lock_calls==1,"standard CPU-visible primary maps its exact authoritative allocation");((unsigned char*)b->_map)[0]=0x34;check(canonical[0]==0x34&&b->uapi_handle==allocation,"CPU-visible map preserves runtime allocation identity and bytes");b->_map=NULL;}
  else {check(!(last_misc&TRITON_D3D11_MISC_LINEAR_EXPORT)&&!r.IsLinearScanout&&measure_calls==0,"non-primary path remains unchanged");d3dkmt_bo_mmap(&dev,b,NULL,b->size);check(b->_map==canonical&&lock_calls==1,"ordinary imported memory preserves CPU map path");b->_map=NULL;}
  /* Runtime identity can rotate before DestroyResource. Close the original open. */
  r.hRTResource.handle=(void*)0x44;
  tritonDestroyResource((D3D10DDI_HDEVICE){&d},(D3D10DDI_HRESOURCE){&r});check(backend.refs==1&&texture_releases==1&&raw_destroy==0&&allocation_live==1,"destroy releases borrowed texture/device without destroying runtime allocation");
  check(consumer_closes==1 && !r.DeallocateByRuntimeResource && !r.hAllocationRTResource.handle,
        "open reference released exactly once after the imported texture");
 }else{check(!consumer_closes && backend.refs==1&&texture.refs==0&&raw_destroy==0&&allocation_live==1,"refusal retains outer allocation and releases every returned texture");if(mode==5)check(texture_releases==1,"failed COM import with nonnull output is released exactly once");}
 tritonDeallocateRuntimeResource(&d,(void*)0x22,0);agx_d3dkmt_pool_finish(&ws.pool);check(!allocation_live && ws.primary_bo_count==0,"owner closes its allocation with no primary BOs remaining");}
int main(void){for(int m=0;m<=20;m++)one(m);printf("RESULT PASS checks=%u\n",checks);return 0;}
