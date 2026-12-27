/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * SRV / RTV / DSV / UAV create + destroy, clear handlers, flush,
 * SetRenderTargets, and per-stage SRV/UAV binding.
 *
 * View dimensions are picked from the RESOURCE, not from the view: a
 * single-slice view (ArraySize=1) of an array resource still needs an
 * *ARRAY dimension to expose FirstArraySlice, and a cube resource is a
 * cube array iff ArraySize > 6 (a cube is 6 faces). D3D11 has no cube
 * RTV/DSV dimension, so cubes bind as TEXTURE2DARRAY with the faces as
 * array slices.
 */

#include "triton.h"
#include "triton_log.h"
#include "tritonFirstDraw.h"
#include "tritonDxgi.h"
#include "tritonFdGate.h"

/* ---------- per-resource view list + rotation support ---------- */

void
tritonResourceLinkView(PTRITON_RESOURCE r, TRITON_VIEWLINK *l,
                       TRITON_VIEW_KIND kind)
{
    l->kind   = kind;
    l->pNext  = r->pViewList;
    l->ppPrev = &r->pViewList;
    if (r->pViewList)
        r->pViewList->ppPrev = &l->pNext;
    r->pViewList = l;
}

void
tritonViewUnlink(TRITON_VIEWLINK *l)
{
    if (!l->ppPrev)
        return;
    *l->ppPrev = l->pNext;
    if (l->pNext)
        l->pNext->ppPrev = l->ppPrev;
    l->pNext  = NULL;
    l->ppPrev = NULL;
}

/* Recreate every host view of r against its (rotated) host resource.
 * The wrapper objects and their DDI handles stay put; only the wrapped
 * host COM view is replaced. Descs are recovered from the old views
 * (GetDesc), so nothing has to be stored at create time. Views created
 * through the WDDM 2.0 *View1 paths come back as base views: the only
 * extension field (PlaneSlice) is video-format-only. */
HRESULT
tritonResourceRecreateViews(PTRITON_DEVICE pD, PTRITON_RESOURCE r)
{
    HRESULT worst = S_OK;
    TRITON_VIEWLINK *l;
    for (l = r->pViewList; l; l = l->pNext) {
        HRESULT hr = S_OK;
        switch (l->kind) {
        case TRITON_VIEW_RTV: {
            PTRITON_RTVIEW v = CONTAINING_RECORD(l, TRITON_RTVIEW, link);
            D3D11_RENDER_TARGET_VIEW_DESC d;
            if (!v->pRTV) break;
            ID3D11RenderTargetView_GetDesc(v->pRTV, &d);
            ID3D11RenderTargetView_Release(v->pRTV);
            v->pRTV = NULL;
            hr = ID3D11Device1_CreateRenderTargetView(pD->pDev1, r->pResource,
                                                      &d, &v->pRTV);
            break;
        }
        case TRITON_VIEW_SRV: {
            PTRITON_SRVIEW v = CONTAINING_RECORD(l, TRITON_SRVIEW, link);
            D3D11_SHADER_RESOURCE_VIEW_DESC d;
            if (!v->pSRV) break;
            ID3D11ShaderResourceView_GetDesc(v->pSRV, &d);
            ID3D11ShaderResourceView_Release(v->pSRV);
            v->pSRV = NULL;
            hr = ID3D11Device1_CreateShaderResourceView(pD->pDev1, r->pResource,
                                                        &d, &v->pSRV);
            break;
        }
        case TRITON_VIEW_DSV: {
            PTRITON_DSVIEW v = CONTAINING_RECORD(l, TRITON_DSVIEW, link);
            D3D11_DEPTH_STENCIL_VIEW_DESC d;
            if (!v->pDSV) break;
            ID3D11DepthStencilView_GetDesc(v->pDSV, &d);
            ID3D11DepthStencilView_Release(v->pDSV);
            v->pDSV = NULL;
            hr = ID3D11Device1_CreateDepthStencilView(pD->pDev1, r->pResource,
                                                      &d, &v->pDSV);
            break;
        }
        case TRITON_VIEW_UAV: {
            PTRITON_UAVIEW v = CONTAINING_RECORD(l, TRITON_UAVIEW, link);
            D3D11_UNORDERED_ACCESS_VIEW_DESC d;
            if (!v->pUAV) break;
            ID3D11UnorderedAccessView_GetDesc(v->pUAV, &d);
            ID3D11UnorderedAccessView_Release(v->pUAV);
            v->pUAV = NULL;
            hr = ID3D11Device1_CreateUnorderedAccessView(pD->pDev1, r->pResource,
                                                         &d, &v->pUAV);
            break;
        }
        }
        if (FAILED(hr)) {
            TR_LOG("RecreateViews: kind=%d hr=0x%08lx", l->kind, hr);
            worst = hr;
        }
    }
    return worst;
}

enum {
    TRITON_SRV_STAGE_VS = 0,
    TRITON_SRV_STAGE_PS,
    TRITON_SRV_STAGE_GS,
    TRITON_SRV_STAGE_HS,
    TRITON_SRV_STAGE_DS,
    TRITON_SRV_STAGE_CS,
    TRITON_SRV_STAGE_COUNT
};

static void
tritonGetStageSrvs(PTRITON_DEVICE pD, UINT stage,
                   ID3D11ShaderResourceView **views)
{
    const UINT count = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

    switch (stage) {
    case TRITON_SRV_STAGE_VS:
        ID3D11DeviceContext1_VSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_PS:
        ID3D11DeviceContext1_PSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_GS:
        ID3D11DeviceContext1_GSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_HS:
        ID3D11DeviceContext1_HSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_DS:
        ID3D11DeviceContext1_DSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_CS:
        ID3D11DeviceContext1_CSGetShaderResources(pD->pCtx1, 0, count, views);
        break;
    }
}

static void
tritonSetStageSrvs(PTRITON_DEVICE pD, UINT stage,
                   ID3D11ShaderResourceView *const *views)
{
    const UINT count = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

    switch (stage) {
    case TRITON_SRV_STAGE_VS:
        ID3D11DeviceContext1_VSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_PS:
        ID3D11DeviceContext1_PSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_GS:
        ID3D11DeviceContext1_GSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_HS:
        ID3D11DeviceContext1_HSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_DS:
        ID3D11DeviceContext1_DSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    case TRITON_SRV_STAGE_CS:
        ID3D11DeviceContext1_CSSetShaderResources(pD->pCtx1, 0, count, views);
        break;
    }
}

static PTRITON_RTVIEW
tritonFindRotatedRtv(const DXGI_DDI_HRESOURCE *resources, UINT count,
                     ID3D11RenderTargetView *view)
{
    UINT i;

    if (view == NULL)
        return NULL;
    for (i = 0; i < count; ++i) {
        PTRITON_RESOURCE r =
            (PTRITON_RESOURCE)(uintptr_t)resources[i];
        TRITON_VIEWLINK *link;

        for (link = r->pViewList; link != NULL; link = link->pNext) {
            if (link->kind == TRITON_VIEW_RTV) {
                PTRITON_RTVIEW candidate =
                    CONTAINING_RECORD(link, TRITON_RTVIEW, link);
                if (candidate->pRTV == view)
                    return candidate;
            }
        }
    }
    return NULL;
}

static PTRITON_SRVIEW
tritonFindRotatedSrv(const DXGI_DDI_HRESOURCE *resources, UINT count,
                     ID3D11ShaderResourceView *view)
{
    UINT i;

    if (view == NULL)
        return NULL;
    for (i = 0; i < count; ++i) {
        PTRITON_RESOURCE r =
            (PTRITON_RESOURCE)(uintptr_t)resources[i];
        TRITON_VIEWLINK *link;

        for (link = r->pViewList; link != NULL; link = link->pNext) {
            if (link->kind == TRITON_VIEW_SRV) {
                PTRITON_SRVIEW candidate =
                    CONTAINING_RECORD(link, TRITON_SRVIEW, link);
                if (candidate->pSRV == view)
                    return candidate;
            }
        }
    }
    return NULL;
}

static PTRITON_DSVIEW
tritonFindRotatedDsv(const DXGI_DDI_HRESOURCE *resources, UINT count,
                     ID3D11DepthStencilView *view)
{
    UINT i;

    if (view == NULL)
        return NULL;
    for (i = 0; i < count; ++i) {
        PTRITON_RESOURCE r =
            (PTRITON_RESOURCE)(uintptr_t)resources[i];
        TRITON_VIEWLINK *link;

        for (link = r->pViewList; link != NULL; link = link->pNext) {
            if (link->kind == TRITON_VIEW_DSV) {
                PTRITON_DSVIEW candidate =
                    CONTAINING_RECORD(link, TRITON_DSVIEW, link);
                if (candidate->pDSV == view)
                    return candidate;
            }
        }
    }
    return NULL;
}

static PTRITON_UAVIEW
tritonFindRotatedUav(const DXGI_DDI_HRESOURCE *resources, UINT count,
                     ID3D11UnorderedAccessView *view)
{
    UINT i;

    if (view == NULL)
        return NULL;
    for (i = 0; i < count; ++i) {
        PTRITON_RESOURCE r =
            (PTRITON_RESOURCE)(uintptr_t)resources[i];
        TRITON_VIEWLINK *link;

        for (link = r->pViewList; link != NULL; link = link->pNext) {
            if (link->kind == TRITON_VIEW_UAV) {
                PTRITON_UAVIEW candidate =
                    CONTAINING_RECORD(link, TRITON_UAVIEW, link);
                if (candidate->pUAV == view)
                    return candidate;
            }
        }
    }
    return NULL;
}

/* DXGI rotates the backing identity while DDI resource and view handles stay
 * fixed. The host immediate context retains its own references to bound COM
 * views, so replacing only each wrapper's view leaves rendering aimed at the
 * pre-rotation resource. Snapshot the live view bindings, recreate the views,
 * and reapply only stages that referenced a rotated resource. */
HRESULT
tritonRotateResourceViews(PTRITON_DEVICE pD,
                          const DXGI_DDI_HRESOURCE *resources,
                          UINT resourceCount)
{
    ID3D11RenderTargetView *oldRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11RenderTargetView *newRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    PTRITON_RTVIEW rtvMap[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView *oldDsv = NULL;
    ID3D11DepthStencilView *newDsv = NULL;
    PTRITON_DSVIEW dsvMap = NULL;
    ID3D11UnorderedAccessView *oldOmUavs[D3D11_1_UAV_SLOT_COUNT] = {};
    ID3D11UnorderedAccessView *newOmUavs[D3D11_1_UAV_SLOT_COUNT] = {};
    PTRITON_UAVIEW omUavMap[D3D11_1_UAV_SLOT_COUNT] = {};
    ID3D11UnorderedAccessView *oldCsUavs[D3D11_1_UAV_SLOT_COUNT] = {};
    ID3D11UnorderedAccessView *newCsUavs[D3D11_1_UAV_SLOT_COUNT] = {};
    PTRITON_UAVIEW csUavMap[D3D11_1_UAV_SLOT_COUNT] = {};
    ID3D11ShaderResourceView
        *oldSrvs[TRITON_SRV_STAGE_COUNT]
                 [D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    ID3D11ShaderResourceView
        *newSrvs[TRITON_SRV_STAGE_COUNT]
                 [D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    PTRITON_SRVIEW
        srvMap[TRITON_SRV_STAGE_COUNT]
              [D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    UINT keepCounts[D3D11_1_UAV_SLOT_COUNT];
    BOOL hasKind[4] = {};
    BOOL omChanged = FALSE;
    BOOL csChanged = FALSE;
    BOOL srvChanged[TRITON_SRV_STAGE_COUNT] = {};
    UINT reboundRtvs = 0;
    UINT reboundSrvs = 0;
    UINT reboundDsvs = 0;
    UINT reboundUavs = 0;
    UINT boundRtvCount = 0;
    HRESULT worst = S_OK;
    UINT i;
    UINT stage;

    if (pD == NULL || pD->pCtx1 == NULL || resources == NULL)
        return E_INVALIDARG;

    for (i = 0; i < resourceCount; ++i) {
        PTRITON_RESOURCE r =
            (PTRITON_RESOURCE)(uintptr_t)resources[i];
        TRITON_VIEWLINK *link;

        if (r == NULL)
            return E_INVALIDARG;
        for (link = r->pViewList; link != NULL; link = link->pNext)
            hasKind[(UINT)link->kind] = TRUE;
    }

    if (hasKind[TRITON_VIEW_RTV] || hasKind[TRITON_VIEW_DSV] ||
        hasKind[TRITON_VIEW_UAV]) {
        /* RTV and pixel-UAV slots share the OM namespace.  The D3D11
         * contract requires UAVStartSlot to equal the number of bound RTVs;
         * querying eight RTVs and all 64 UAVs from slot zero is overlapping
         * and may return no RTV state.  That left the immediate context bound
         * to the pre-rotation COM view even after its wrapper was recreated,
         * so DWM repeatedly rendered one primary while DXGI flipped another.
         * Snapshot RTV/DSV first, then query only the legal UAV suffix. */
        ID3D11DeviceContext1_OMGetRenderTargets(
            pD->pCtx1, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtvs,
            &oldDsv);
        for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (oldRtvs[i] != NULL)
                boundRtvCount = i + 1u;
        }
        if (hasKind[TRITON_VIEW_UAV] &&
            boundRtvCount < D3D11_1_UAV_SLOT_COUNT) {
            ID3D11DeviceContext1_OMGetRenderTargetsAndUnorderedAccessViews(
                pD->pCtx1, 0, NULL, NULL, boundRtvCount,
                D3D11_1_UAV_SLOT_COUNT - boundRtvCount,
                &oldOmUavs[boundRtvCount]);
        }
        memcpy(newRtvs, oldRtvs, sizeof(newRtvs));
        memcpy(newOmUavs, oldOmUavs, sizeof(newOmUavs));
        newDsv = oldDsv;
        for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            rtvMap[i] = tritonFindRotatedRtv(
                resources, resourceCount, oldRtvs[i]);
        dsvMap = tritonFindRotatedDsv(resources, resourceCount, oldDsv);
        for (i = 0; i < D3D11_1_UAV_SLOT_COUNT; ++i)
            omUavMap[i] = tritonFindRotatedUav(
                resources, resourceCount, oldOmUavs[i]);
    }
    if (hasKind[TRITON_VIEW_UAV]) {
        ID3D11DeviceContext1_CSGetUnorderedAccessViews(
            pD->pCtx1, 0, D3D11_1_UAV_SLOT_COUNT, oldCsUavs);
        memcpy(newCsUavs, oldCsUavs, sizeof(newCsUavs));
        for (i = 0; i < D3D11_1_UAV_SLOT_COUNT; ++i)
            csUavMap[i] = tritonFindRotatedUav(
                resources, resourceCount, oldCsUavs[i]);
    }
    if (hasKind[TRITON_VIEW_SRV]) {
        for (stage = 0; stage < TRITON_SRV_STAGE_COUNT; ++stage) {
            tritonGetStageSrvs(pD, stage, oldSrvs[stage]);
            memcpy(newSrvs[stage], oldSrvs[stage], sizeof(newSrvs[stage]));
            for (i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i)
                srvMap[stage][i] = tritonFindRotatedSrv(
                    resources, resourceCount, oldSrvs[stage][i]);
        }
    }

    for (i = 0; i < resourceCount; ++i) {
        HRESULT hr = tritonResourceRecreateViews(
            pD, (PTRITON_RESOURCE)(uintptr_t)resources[i]);
        if (FAILED(hr))
            worst = hr;
    }

    for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (rtvMap[i] != NULL) {
            newRtvs[i] = rtvMap[i]->pRTV;
            omChanged = TRUE;
            ++reboundRtvs;
        }
    }
    if (dsvMap != NULL) {
        newDsv = dsvMap->pDSV;
        omChanged = TRUE;
        ++reboundDsvs;
    }
    for (i = 0; i < D3D11_1_UAV_SLOT_COUNT; ++i) {
        keepCounts[i] = D3D11_KEEP_UNORDERED_ACCESS_VIEWS;
        if (omUavMap[i] != NULL) {
            newOmUavs[i] = omUavMap[i]->pUAV;
            omChanged = TRUE;
            ++reboundUavs;
        }
        if (csUavMap[i] != NULL) {
            newCsUavs[i] = csUavMap[i]->pUAV;
            csChanged = TRUE;
            ++reboundUavs;
        }
    }
    for (stage = 0; stage < TRITON_SRV_STAGE_COUNT; ++stage) {
        for (i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
            if (srvMap[stage][i] != NULL) {
                newSrvs[stage][i] = srvMap[stage][i]->pSRV;
                srvChanged[stage] = TRUE;
                ++reboundSrvs;
            }
        }
    }

    if (omChanged) {
        UINT rtvCount = 0;
        UINT firstUav = D3D11_1_UAV_SLOT_COUNT;
        UINT lastUav = 0;

        for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (newRtvs[i] != NULL)
                rtvCount = i + 1;
        }
        for (i = 0; i < D3D11_1_UAV_SLOT_COUNT; ++i) {
            if (newOmUavs[i] != NULL) {
                if (firstUav == D3D11_1_UAV_SLOT_COUNT)
                    firstUav = i;
                lastUav = i;
            }
        }
        if (firstUav != D3D11_1_UAV_SLOT_COUNT) {
            if (rtvCount > firstUav) {
                TR_LOG("RotateViews: invalid OM overlap rtvs=%u first_uav=%u",
                       rtvCount, firstUav);
                worst = E_FAIL;
            } else {
                ID3D11DeviceContext1_OMSetRenderTargetsAndUnorderedAccessViews(
                    pD->pCtx1, rtvCount, newRtvs, newDsv, firstUav,
                    lastUav - firstUav + 1, &newOmUavs[firstUav],
                    &keepCounts[firstUav]);
            }
        } else {
            ID3D11DeviceContext1_OMSetRenderTargets(
                pD->pCtx1, rtvCount, newRtvs, newDsv);
        }
    }
    if (csChanged) {
        ID3D11DeviceContext1_CSSetUnorderedAccessViews(
            pD->pCtx1, 0, D3D11_1_UAV_SLOT_COUNT, newCsUavs, keepCounts);
    }
    for (stage = 0; stage < TRITON_SRV_STAGE_COUNT; ++stage) {
        if (srvChanged[stage])
            tritonSetStageSrvs(pD, stage, newSrvs[stage]);
    }

    for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (oldRtvs[i] != NULL)
            ID3D11RenderTargetView_Release(oldRtvs[i]);
    }
    if (oldDsv != NULL)
        ID3D11DepthStencilView_Release(oldDsv);
    for (i = 0; i < D3D11_1_UAV_SLOT_COUNT; ++i) {
        if (oldOmUavs[i] != NULL)
            ID3D11UnorderedAccessView_Release(oldOmUavs[i]);
        if (oldCsUavs[i] != NULL)
            ID3D11UnorderedAccessView_Release(oldCsUavs[i]);
    }
    for (stage = 0; stage < TRITON_SRV_STAGE_COUNT; ++stage) {
        for (i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
            if (oldSrvs[stage][i] != NULL)
                ID3D11ShaderResourceView_Release(oldSrvs[stage][i]);
        }
    }

    if (reboundRtvs || reboundSrvs || reboundDsvs || reboundUavs) {
        TR_LOG("RotateViews: rebound rtv=%u srv=%u dsv=%u uav=%u",
               reboundRtvs, reboundSrvs, reboundDsvs, reboundUavs);
    }
    return worst;
}

SIZE_T APIENTRY
tritonCalcPrivateRenderTargetViewSize(D3D10DDI_HDEVICE hDevice,
                                      const D3D10DDIARG_CREATERENDERTARGETVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    (void)hDevice;
    (void)pArgs;
    return sizeof(TRITON_RTVIEW);
}

void APIENTRY
tritonCreateRenderTargetView(D3D10DDI_HDEVICE hDevice,
                             const D3D10DDIARG_CREATERENDERTARGETVIEW *pArgs,
                             D3D10DDI_HRENDERTARGETVIEW hRTV,
                             D3D10DDI_HRTRENDERTARGETVIEW hRTRTV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RTVIEW   v  = (PTRITON_RTVIEW)(hRTV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) {
        TR_LOG("CreateRenderTargetView: missing handle (dev=%p view=%p res=%p)",
               (void *)pD, (void *)v, (void *)(r ? r->pResource : NULL));
        tritonSetError(pD, E_INVALIDARG);
        return;
    }

    v->pResource           = r;
    v->pRTV                = NULL;

    D3D11_RENDER_TARGET_VIEW_DESC d = {};
    d.Format = pArgs->Format;

    const BOOL fIsArray = (r->ArraySize > 1);

    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        d.ViewDimension = D3D11_RTV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MipSlice        = pArgs->Tex1D.MipSlice;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
            d.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (r->SampleDesc.Count > 1) {
            if (fIsArray) {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                d.Texture2DMSArray.ArraySize       = pArgs->Tex2D.ArraySize;
            } else {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (fIsArray) {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pArgs->Tex2D.MipSlice;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
        } else {
            d.ViewDimension       = D3D11_RTV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice  = pArgs->Tex2D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
        d.Texture3D.MipSlice    = pArgs->Tex3D.MipSlice;
        d.Texture3D.FirstWSlice = pArgs->Tex3D.FirstW;
        d.Texture3D.WSize       = pArgs->Tex3D.WSize;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice        = pArgs->TexCube.MipSlice;
        d.Texture2DArray.FirstArraySlice = pArgs->TexCube.FirstArraySlice;
        d.Texture2DArray.ArraySize       = pArgs->TexCube.ArraySize;
        break;
    default:
        TR_LOG("CreateRenderTargetView: unknown dimension %d",
               pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }

    HRESULT hr = ID3D11Device1_CreateRenderTargetView(
        pD->pDev1, r->pResource, &d, &v->pRTV);
    if (FAILED(hr)) {
        TR_LOG("CreateRenderTargetView: failed hr=0x%08lx", hr);
        v->pRTV = NULL;
        tritonSetError(pD, hr);
        return;
    }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_RTV);
    tritonResourceNoteOpenedDrawn(pD, r);
}

void APIENTRY
tritonDestroyRenderTargetView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRENDERTARGETVIEW hRTV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    (void)hDevice;
    PTRITON_RTVIEW v = (PTRITON_RTVIEW)(hRTV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pRTV) { ID3D11RenderTargetView_Release(v->pRTV); v->pRTV = NULL; }
    v->pResource = NULL;
}

/* First-draw call map: UAV and render-target binds (first-draw process
 * only for the lines; the counts are interlocked increments). */
static void
tritonFdUavs(const char *where, int counter,
             const D3D11DDI_HUNORDEREDACCESSVIEW *ph, UINT n)
{
    static volatile LONG logged[2];
    char text[300];
    int len = 0, w;
    UINT i, shown = 0;
    BOOL any = FALSE;

    if (ph == NULL || n == 0u || n > D3D11_1_UAV_SLOT_COUNT)
        return;
    for (i = 0; i < n && !any; ++i)
        any = ph[i].pDrvPrivate != NULL;
    if (!any)
        return;
    FD_COUNT(counter);
    if (!tritonFdMapOn() || logged[counter == FD_C_UAV_CS ? 0 : 1] != 0 ||
        InterlockedExchange(&logged[counter == FD_C_UAV_CS ? 0 : 1], 1) != 0)
        return;
    text[0] = '\0';
    for (i = 0; i < n && shown < 4u; ++i) {
        const TRITON_UAVIEW *v = (const TRITON_UAVIEW *)ph[i].pDrvPrivate;
        const TRITON_RESOURCE *r = v ? v->pResource : NULL;
        if (v == NULL)
            continue;
        w = _snprintf_s(text + len, sizeof(text) - len, _TRUNCATE,
                        " [slot %u: %u %ux%u p%u s%u]", i, FD_RID(r));
        len = w > 0 ? len + w : len;
        ++shown;
    }
    tritonFdLog("uav: first non-empty bind for %s count=%u%s", where, n, text);
}

static void
tritonFdRenderTargets(const D3D10DDI_HRENDERTARGETVIEW *phRTVs, UINT nrtv,
                      const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs, UINT nuav)
{
    static volatile LONG rt_logged;
    UINT i;

    tritonFdUavs("output-merger", FD_C_UAV_OM, phUAVs, nuav);
    if (rt_logged || !tritonFdMapOn() || phRTVs == NULL ||
        nrtv > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
        return;
    for (i = 0; i < nrtv; ++i) {
        const TRITON_RTVIEW *v = (const TRITON_RTVIEW *)phRTVs[i].pDrvPrivate;
        const TRITON_RESOURCE *r = v ? v->pResource : NULL;
        if (r != NULL && (r->CreatedAsPrimary || r->IsShared)) {
            if (InterlockedExchange(&rt_logged, 1) == 0)
                tritonFdLog("rt: first primary/shared render target slot=%u "
                            "res=%u %ux%u p%u s%u of %u targets", i,
                            FD_RID(r), nrtv);
            return;
        }
    }
}

void APIENTRY
tritonClearRenderTargetView(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_HRENDERTARGETVIEW hRTV,
                            FLOAT color[4])
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    {
        const TRITON_RTVIEW *fd_v = (const TRITON_RTVIEW *)hRTV.pDrvPrivate;
        const TRITON_RESOURCE *fd_r = fd_v ? fd_v->pResource : NULL;
        FD_COUNT(FD_C_CLEAR_RTV);
        FD_FIRST_DETAIL("clear: first ClearRenderTargetView dst=%u %ux%u "
                        "p%u s%u", FD_RID(fd_r));
    }
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RTVIEW v  = (PTRITON_RTVIEW)(hRTV.pDrvPrivate);
    if (!pD || !v || !v->pRTV) return;
    ID3D11DeviceContext1_ClearRenderTargetView(pD->pCtx1, v->pRTV, color);
}

void APIENTRY
tritonClearDepthStencilView(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                            UINT Flags, FLOAT Depth, UINT8 Stencil)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    {
        const TRITON_DSVIEW *fd_v = (const TRITON_DSVIEW *)hDSV.pDrvPrivate;
        const TRITON_RESOURCE *fd_r = fd_v ? fd_v->pResource : NULL;
        FD_COUNT(FD_C_CLEAR_DSV);
        FD_FIRST_DETAIL("clear: first ClearDepthStencilView dst=%u %ux%u "
                        "p%u s%u flags=0x%x", FD_RID(fd_r), Flags);
    }
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_DSVIEW v  = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    if (!pD || !v || !v->pDSV) return;
    /* DDI uses identical bit layout to D3D11_CLEAR_DEPTH/_STENCIL. */
    ID3D11DeviceContext1_ClearDepthStencilView(pD->pCtx1, v->pDSV, Flags, Depth, Stencil);
}

BOOL
tritonCheckDeviceRemovedAt(PTRITON_DEVICE pD, const char *who)
{
    HRESULT reason;

    if (!pD || !pD->pDev1)
        return FALSE;
    reason = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
    if (reason == S_OK)
        return FALSE;
    TR_LOG("DeviceRemoved: %s reason=0x%08lx",
           who ? who : "?", (unsigned long)reason);
    tritonFdLog("device-removed: %s reason=0x%08lx",
                who ? who : "?", (unsigned long)reason);
    tritonSetErrorAt(pD, D3DDDIERR_DEVICEREMOVED, who);
    return TRUE;
}

/* A surface another process samples (a DirectComposition or redirection
 * surface dwm.exe composes) has no GPU ordering between the two processes:
 * drawing runs on the Vulkan driver's own contexts, which the runtime's sync
 * tokens never reach. So the producer finishes its work before the hand-over,
 * as presents and shared destroys already do. Without the wait the reader can
 * compose the previous pixels and keep them until that region is drawn again.
 *
 * dwm.exe never waits: it is the reader, and one slow frame would stop the
 * whole desktop. AgxwSharedFlushWait = 0 in the driver key turns this off. */
static INIT_ONCE g_shared_wait_once = INIT_ONCE_STATIC_INIT;
static BOOL g_shared_wait_is_dwm;
static volatile LONG g_shared_wait_logged;

static BOOL CALLBACK
tritonSharedWaitReadProcess(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WCHAR image[MAX_PATH];
    DWORD len;

    (void)once; (void)param; (void)ctx;
    len = GetModuleFileNameW(NULL, image, ARRAYSIZE(image));
    g_shared_wait_is_dwm = len != 0u && len < ARRAYSIZE(image) &&
        tritonFdBaseNameIs((const uint16_t *)image, len, "dwm.exe");
    return TRUE;
}

/* Returns FALSE when the device was removed. */
BOOL
tritonSharedWait(PTRITON_DEVICE pD, const char *who)
{
    LONG live;
    HRESULT hr;

    live = InterlockedCompareExchange(&pD->sharedSurfacesLive, 0, 0);
    if (live <= 0)
        return TRUE;
    InitOnceExecuteOnce(&g_shared_wait_once, tritonSharedWaitReadProcess,
                        NULL, NULL);
    if (g_shared_wait_is_dwm || !tritonSharedFlushWaitOn())
        return TRUE;
    hr = tritonDeviceFlushAndWait(pD);
    if (FAILED(hr) || g_shared_wait_logged < 8) {
        if (InterlockedIncrement(&g_shared_wait_logged) <= 32)
            tritonFdLog("shared-wait: %s shared=%ld hr=0x%08lx", who,
                        (long)live, (unsigned long)hr);
    }
    return !tritonCheckDeviceRemoved(pD);
}

void APIENTRY
tritonFlush(D3D10DDI_HDEVICE hDevice)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    FD_COUNT(FD_C_FLUSH);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pD->pCtx1) return;
    ID3D11DeviceContext1_Flush(pD->pCtx1);
    if (tritonCheckDeviceRemoved(pD))
        return;
    (void)tritonSharedWait(pD, "flush");
}

BOOL APIENTRY
tritonFlush11_1(D3D10DDI_HDEVICE hDevice, UINT FlushFlags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    FD_COUNT(FD_C_FLUSH);
    (void)FlushFlags;
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pD->pCtx1) return FALSE;
    ID3D11DeviceContext1_Flush(pD->pCtx1);
    if (tritonCheckDeviceRemoved(pD))
        return FALSE;
    return tritonSharedWait(pD, "flush11_1");
}

void APIENTRY
tritonSetRenderTargets(D3D10DDI_HDEVICE hDevice,
                       const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                       UINT NumRTVs,
                       UINT ClearSlots,
                       D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                       const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                       const UINT *pUAVInitialCounts,
                       UINT UAVStartSlot,
                       UINT NumUAVs,
                       UINT UAVRangeStart,
                       UINT UAVRangeSize)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    FD_COUNT(FD_C_RT_SET);
    tritonFdRenderTargets(phRTVs, NumRTVs, phUAVs, NumUAVs);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pD->pCtx1) return;

    /* `ClearSlots` (DDI) signals additional slots beyond NumRTVs that
     * were previously bound and should be unbound. D3D11's
     * `OMSetRenderTargets*` already auto-unbinds slots beyond the
     * supplied NumViews, so we pass NumRTVs and let D3D11 handle it.
     * Passing NumRTVs+ClearSlots would conflict with `UAVStartSlot`
     * (defined as >= NumRTVs but may be < NumRTVs+ClearSlots). */
    if (NumRTVs > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        TR_LOG("SetRenderTargets: NumRTVs %u exceeds max %u",
               NumRTVs, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    (void)ClearSlots;
    ID3D11RenderTargetView *aRTV[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (UINT i = 0; i < NumRTVs; ++i) {
        PTRITON_RTVIEW v = phRTVs
            ? (PTRITON_RTVIEW)(phRTVs[i].pDrvPrivate)
            : NULL;
        aRTV[i] = v ? v->pRTV : NULL;
    }

    PTRITON_DSVIEW dsv = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    ID3D11DepthStencilView *pDSV = dsv ? dsv->pDSV : NULL;

    if (NumUAVs == 0) {
        ID3D11DeviceContext1_OMSetRenderTargets(pD->pCtx1, NumRTVs, aRTV, pDSV);
    } else {
        if (UAVStartSlot >= D3D11_1_UAV_SLOT_COUNT ||
            NumUAVs > D3D11_1_UAV_SLOT_COUNT - UAVStartSlot) {
            tritonSetError(pD, E_INVALIDARG);
            return;
        }
        ID3D11UnorderedAccessView *aUAV[D3D11_1_UAV_SLOT_COUNT] = {};
        for (UINT i = 0; i < NumUAVs; ++i) {
            PTRITON_UAVIEW u = phUAVs
                ? (PTRITON_UAVIEW)(phUAVs[i].pDrvPrivate)
                : NULL;
            aUAV[i] = u ? u->pUAV : NULL;
        }
        (void)UAVRangeStart; (void)UAVRangeSize;
        ID3D11DeviceContext1_OMSetRenderTargetsAndUnorderedAccessViews(
            pD->pCtx1, NumRTVs, aRTV, pDSV,
            UAVStartSlot, NumUAVs, aUAV, pUAVInitialCounts);
    }
}

/* ---------- ShaderResourceView ---------- */

SIZE_T APIENTRY
tritonCalcPrivateSRVSize(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_SRVIEW);
}

void APIENTRY
tritonCreateSRV(D3D10DDI_HDEVICE hDevice,
                const D3D11DDIARG_CREATESHADERRESOURCEVIEW *pArgs,
                D3D10DDI_HSHADERRESOURCEVIEW hSRV,
                D3D10DDI_HRTSHADERRESOURCEVIEW hRTSRV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_SRVIEW   v  = (PTRITON_SRVIEW)(hSRV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }
    v->pResource = r;
    v->pSRV      = NULL;

    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = pArgs->Format;
    const BOOL fIsArray = (r->ArraySize > 1);
    const BOOL fIsCubeArray = (r->ArraySize > 6);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        break;
    case D3D11DDIRESOURCE_BUFFEREX:
        d.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        d.BufferEx.FirstElement = pArgs->BufferEx.FirstElement;
        d.BufferEx.NumElements  = pArgs->BufferEx.NumElements;
        d.BufferEx.Flags        = pArgs->BufferEx.Flags;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MostDetailedMip = pArgs->Tex1D.MostDetailedMip;
            d.Texture1DArray.MipLevels       = pArgs->Tex1D.MipLevels;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
            d.Texture1D.MostDetailedMip = pArgs->Tex1D.MostDetailedMip;
            d.Texture1D.MipLevels       = pArgs->Tex1D.MipLevels;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (r->SampleDesc.Count > 1) {
            if (fIsArray) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                d.Texture2DMSArray.ArraySize       = pArgs->Tex2D.ArraySize;
            } else {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (fIsArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MostDetailedMip = pArgs->Tex2D.MostDetailedMip;
            d.Texture2DArray.MipLevels       = pArgs->Tex2D.MipLevels;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MostDetailedMip = pArgs->Tex2D.MostDetailedMip;
            d.Texture2D.MipLevels       = pArgs->Tex2D.MipLevels;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
        d.Texture3D.MostDetailedMip = pArgs->Tex3D.MostDetailedMip;
        d.Texture3D.MipLevels       = pArgs->Tex3D.MipLevels;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        if (fIsCubeArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
            d.TextureCubeArray.MostDetailedMip = pArgs->TexCube.MostDetailedMip;
            d.TextureCubeArray.MipLevels       = pArgs->TexCube.MipLevels;
            d.TextureCubeArray.First2DArrayFace= pArgs->TexCube.First2DArrayFace;
            d.TextureCubeArray.NumCubes        = pArgs->TexCube.NumCubes;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            d.TextureCube.MostDetailedMip = pArgs->TexCube.MostDetailedMip;
            d.TextureCube.MipLevels       = pArgs->TexCube.MipLevels;
        }
        break;
    default:
        TR_LOG("CreateSRV: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    HRESULT hr = ID3D11Device1_CreateShaderResourceView(pD->pDev1, r->pResource, &d, &v->pSRV);
    if (FAILED(hr)) { TR_LOG("CreateSRV: 0x%08lx", hr); v->pSRV = NULL; tritonSetError(pD, hr); return; }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_SRV);
}

void APIENTRY
tritonDestroySRV(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSRV)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    PTRITON_SRVIEW v = (PTRITON_SRVIEW)(hSRV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pSRV) { ID3D11ShaderResourceView_Release(v->pSRV); v->pSRV = NULL; }
    v->pResource = NULL;
}

/* ---------- DepthStencilView ---------- */

SIZE_T APIENTRY
tritonCalcPrivateDSVSize(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_DSVIEW);
}

void APIENTRY
tritonCreateDSV(D3D10DDI_HDEVICE hDevice,
                const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pArgs,
                D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                D3D10DDI_HRTDEPTHSTENCILVIEW hRTDSV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_DSVIEW   v  = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }
    v->pResource = r;
    v->pDSV      = NULL;

    D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
    d.Format = pArgs->Format;
    d.Flags  = pArgs->Flags;
    const BOOL fIsArray = (r->ArraySize > 1);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MipSlice        = pArgs->Tex1D.MipSlice;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
            d.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (r->SampleDesc.Count > 1) {
            if (fIsArray) {
                d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                d.Texture2DMSArray.ArraySize       = pArgs->Tex2D.ArraySize;
            } else {
                d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
            }
        } else if (fIsArray) {
            d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pArgs->Tex2D.MipSlice;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
        } else {
            d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice = pArgs->Tex2D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice        = pArgs->TexCube.MipSlice;
        d.Texture2DArray.FirstArraySlice = pArgs->TexCube.FirstArraySlice;
        d.Texture2DArray.ArraySize       = pArgs->TexCube.ArraySize;
        break;
    default:
        TR_LOG("CreateDSV: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    HRESULT hr = ID3D11Device1_CreateDepthStencilView(pD->pDev1, r->pResource, &d, &v->pDSV);
    if (FAILED(hr)) { TR_LOG("CreateDSV: 0x%08lx", hr); v->pDSV = NULL; tritonSetError(pD, hr); return; }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_DSV);
}

void APIENTRY
tritonDestroyDSV(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hDSV)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    PTRITON_DSVIEW v = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pDSV) { ID3D11DepthStencilView_Release(v->pDSV); v->pDSV = NULL; }
    v->pResource = NULL;
}

/* ---------- UnorderedAccessView ---------- */

SIZE_T APIENTRY
tritonCalcPrivateUAVSize(D3D10DDI_HDEVICE hDev, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_UAVIEW);
}

void APIENTRY
tritonCreateUAV(D3D10DDI_HDEVICE hDevice,
                const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *pArgs,
                D3D11DDI_HUNORDEREDACCESSVIEW hUAV,
                D3D11DDI_HRTUNORDEREDACCESSVIEW hRTUAV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_UAVIEW   v  = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }
    v->pResource = r;
    v->pUAV      = NULL;

    D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = pArgs->Format;
    const BOOL fIsArray = (r->ArraySize > 1);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX:
        d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        d.Buffer.Flags        = pArgs->Buffer.Flags;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MipSlice        = pArgs->Tex1D.MipSlice;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
            d.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (fIsArray) {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pArgs->Tex2D.MipSlice;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
        } else {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice = pArgs->Tex2D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
        d.Texture3D.MipSlice    = pArgs->Tex3D.MipSlice;
        d.Texture3D.FirstWSlice = pArgs->Tex3D.FirstW;
        d.Texture3D.WSize       = pArgs->Tex3D.WSize;
        break;
    default:
        TR_LOG("CreateUAV: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    HRESULT hr = ID3D11Device1_CreateUnorderedAccessView(pD->pDev1, r->pResource, &d, &v->pUAV);
    if (FAILED(hr)) { TR_LOG("CreateUAV: 0x%08lx", hr); v->pUAV = NULL; tritonSetError(pD, hr); return; }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_UAV);
}

void APIENTRY
tritonDestroyUAV(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hUAV)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    PTRITON_UAVIEW v = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pUAV) { ID3D11UnorderedAccessView_Release(v->pUAV); v->pUAV = NULL; }
    v->pResource = NULL;
}

void APIENTRY
tritonClearUAVUint(D3D10DDI_HDEVICE hDevice, D3D11DDI_HUNORDEREDACCESSVIEW hUAV,
                   const UINT Values[4])
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    {
        const TRITON_UAVIEW *fd_v = (const TRITON_UAVIEW *)hUAV.pDrvPrivate;
        const TRITON_RESOURCE *fd_r = fd_v ? fd_v->pResource : NULL;
        FD_COUNT(FD_C_CLEAR_UAV);
        FD_FIRST_DETAIL("clear: first ClearUnorderedAccessViewUint dst=%u %ux%u p%u s%u", FD_RID(fd_r));
    }
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_UAVIEW v  = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    if (!pD || !v || !v->pUAV) return;
    ID3D11DeviceContext1_ClearUnorderedAccessViewUint(pD->pCtx1, v->pUAV, Values);
}

void APIENTRY
tritonClearUAVFloat(D3D10DDI_HDEVICE hDevice, D3D11DDI_HUNORDEREDACCESSVIEW hUAV,
                    const FLOAT Values[4])
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    {
        const TRITON_UAVIEW *fd_v = (const TRITON_UAVIEW *)hUAV.pDrvPrivate;
        const TRITON_RESOURCE *fd_r = fd_v ? fd_v->pResource : NULL;
        FD_COUNT(FD_C_CLEAR_UAV);
        FD_FIRST_DETAIL("clear: first ClearUnorderedAccessViewFloat dst=%u %ux%u p%u s%u", FD_RID(fd_r));
    }
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_UAVIEW v  = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    if (!pD || !v || !v->pUAV) return;
    ID3D11DeviceContext1_ClearUnorderedAccessViewFloat(pD->pCtx1, v->pUAV, Values);
}

void APIENTRY
tritonCopyStructureCount(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDstBuffer,
                         UINT DstAlignedByteOffset, D3D11DDI_HUNORDEREDACCESSVIEW hSrcUAV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE d  = (PTRITON_RESOURCE)(hDstBuffer.pDrvPrivate);
    PTRITON_UAVIEW   v  = (PTRITON_UAVIEW)(hSrcUAV.pDrvPrivate);
    if (!pD || !d || !v || !d->pResource || !v->pUAV) return;
    ID3D11DeviceContext1_CopyStructureCount(
        pD->pCtx1, (ID3D11Buffer *)d->pResource, DstAlignedByteOffset, v->pUAV);
}

/* ---------- Per-stage SRV bind ---------- */

#define TR_SRV_SETTER(stage, ctx_method)                                                 \
void APIENTRY                                                                 \
triton ## stage ## SetShaderResources(D3D10DDI_HDEVICE hDevice, UINT Start, UINT N,      \
                                      const D3D10DDI_HSHADERRESOURCEVIEW *ph)            \
{                                                                                        \
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return); \
    TRITON_DDI_PROGRESS(); \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);                           \
    if (!pD) return;                                                                     \
    if (N > D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)                                \
        N = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;                                \
    ID3D11ShaderResourceView *a[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};      \
    for (UINT i = 0; i < N; ++i) {                                                       \
        PTRITON_SRVIEW v = ph                                                            \
            ? (PTRITON_SRVIEW)(ph[i].pDrvPrivate)                                        \
            : NULL;                                                                      \
        a[i] = v ? v->pSRV : NULL;                                                       \
    }                                                                                    \
    ID3D11DeviceContext1_##ctx_method(pD->pCtx1, Start, N, a);                           \
}

TR_SRV_SETTER(Vs, VSSetShaderResources)
TR_SRV_SETTER(Ps, PSSetShaderResources)
TR_SRV_SETTER(Gs, GSSetShaderResources)
TR_SRV_SETTER(Hs, HSSetShaderResources)
TR_SRV_SETTER(Ds, DSSetShaderResources)
TR_SRV_SETTER(Cs, CSSetShaderResources)

#undef TR_SRV_SETTER

void APIENTRY
tritonCsSetUAVs(D3D10DDI_HDEVICE hDevice, UINT Start, UINT N,
                const D3D11DDI_HUNORDEREDACCESSVIEW *ph, const UINT *pInitial)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    tritonFdUavs("compute", FD_C_UAV_CS, ph, N);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD) return;
    if (N > D3D11_1_UAV_SLOT_COUNT || Start >= D3D11_1_UAV_SLOT_COUNT ||
        N + Start > D3D11_1_UAV_SLOT_COUNT) {
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    ID3D11UnorderedAccessView *a[D3D11_1_UAV_SLOT_COUNT] = {};
    for (UINT i = 0; i < N; ++i) {
        PTRITON_UAVIEW v = ph
            ? (PTRITON_UAVIEW)(ph[i].pDrvPrivate)
            : NULL;
        a[i] = v ? v->pUAV : NULL;
    }
    ID3D11DeviceContext1_CSSetUnorderedAccessViews(pD->pCtx1, Start, N, a, pInitial);
}

void APIENTRY
tritonGenerateMips(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADERRESOURCEVIEW hSRV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_SRVIEW v  = (PTRITON_SRVIEW)(hSRV.pDrvPrivate);
    if (!pD || !v || !v->pSRV) return;
    ID3D11DeviceContext1_GenerateMips(pD->pCtx1, v->pSRV);
}

/* ---------- WDDM 2.0 view-create variants ----------
 *
 * The WDDM 2.0 ARG structs add PlaneSlice (Tex2D only) for planar /
 * video formats. Forward through ID3D11Device3::Create*View1 with
 * PlaneSlice plumbed into the matching D3D11_*_VIEW_DESC1 union member.
 * The *View1 interfaces derive from their base view interface, so the
 * result is stored as the base pointer.
 *
 * Without Device3 the call routes through the 11.x create path instead;
 * PlaneSlice is dropped, which is harmless for non-planar formats. */

SIZE_T APIENTRY
tritonCalcPrivateSRVSize_WDDM2_0(D3D10DDI_HDEVICE hDev,
                                 const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_SRVIEW);
}

void APIENTRY
tritonCreateSRV_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                        const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *pArgs,
                        D3D10DDI_HSHADERRESOURCEVIEW hSRV,
                        D3D10DDI_HRTSHADERRESOURCEVIEW hRTSRV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_SRVIEW   v  = (PTRITON_SRVIEW)(hSRV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }

    if (!pD->pDev3) {
        D3D11DDIARG_CREATESHADERRESOURCEVIEW a = {};
        a.hDrvResource      = pArgs->hDrvResource;
        a.Format            = pArgs->Format;
        a.ResourceDimension = pArgs->ResourceDimension;
        a.Buffer            = pArgs->Buffer;
        a.Tex1D             = pArgs->Tex1D;
        a.Tex2D.MostDetailedMip = pArgs->Tex2D.MostDetailedMip;
        a.Tex2D.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
        a.Tex2D.MipLevels       = pArgs->Tex2D.MipLevels;
        a.Tex2D.ArraySize       = pArgs->Tex2D.ArraySize;
        a.Tex3D             = pArgs->Tex3D;
        a.TexCube           = pArgs->TexCube;
        a.BufferEx          = pArgs->BufferEx;
        tritonCreateSRV(hDevice, &a, hSRV, hRTSRV);
        return;
    }

    v->pResource = r;
    v->pSRV      = NULL;

    D3D11_SHADER_RESOURCE_VIEW_DESC1 d = {};
    d.Format = pArgs->Format;
    const BOOL fIsArray     = (r->ArraySize > 1);
    const BOOL fIsCubeArray = (r->ArraySize > 6);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        break;
    case D3D11DDIRESOURCE_BUFFEREX:
        d.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        d.BufferEx.FirstElement = pArgs->BufferEx.FirstElement;
        d.BufferEx.NumElements  = pArgs->BufferEx.NumElements;
        d.BufferEx.Flags        = pArgs->BufferEx.Flags;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MostDetailedMip = pArgs->Tex1D.MostDetailedMip;
            d.Texture1DArray.MipLevels       = pArgs->Tex1D.MipLevels;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
            d.Texture1D.MostDetailedMip = pArgs->Tex1D.MostDetailedMip;
            d.Texture1D.MipLevels       = pArgs->Tex1D.MipLevels;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (r->SampleDesc.Count > 1) {
            if (fIsArray) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                d.Texture2DMSArray.ArraySize       = pArgs->Tex2D.ArraySize;
            } else {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (fIsArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MostDetailedMip = pArgs->Tex2D.MostDetailedMip;
            d.Texture2DArray.MipLevels       = pArgs->Tex2D.MipLevels;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
            d.Texture2DArray.PlaneSlice      = pArgs->Tex2D.PlaneSlice;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MostDetailedMip = pArgs->Tex2D.MostDetailedMip;
            d.Texture2D.MipLevels       = pArgs->Tex2D.MipLevels;
            d.Texture2D.PlaneSlice      = pArgs->Tex2D.PlaneSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
        d.Texture3D.MostDetailedMip = pArgs->Tex3D.MostDetailedMip;
        d.Texture3D.MipLevels       = pArgs->Tex3D.MipLevels;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        if (fIsCubeArray) {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
            d.TextureCubeArray.MostDetailedMip = pArgs->TexCube.MostDetailedMip;
            d.TextureCubeArray.MipLevels       = pArgs->TexCube.MipLevels;
            d.TextureCubeArray.First2DArrayFace= pArgs->TexCube.First2DArrayFace;
            d.TextureCubeArray.NumCubes        = pArgs->TexCube.NumCubes;
        } else {
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            d.TextureCube.MostDetailedMip = pArgs->TexCube.MostDetailedMip;
            d.TextureCube.MipLevels       = pArgs->TexCube.MipLevels;
        }
        break;
    default:
        TR_LOG("CreateSRV_WDDM2_0: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    ID3D11ShaderResourceView1 *pView1 = NULL;
    HRESULT hr = ID3D11Device3_CreateShaderResourceView1(
        pD->pDev3, r->pResource, &d, &pView1);
    if (FAILED(hr)) { TR_LOG("CreateSRV_WDDM2_0: 0x%08lx", hr); pView1 = NULL; tritonSetError(pD, hr); }
    v->pSRV = (ID3D11ShaderResourceView *)pView1;
    if (v->pSRV) tritonResourceLinkView(r, &v->link, TRITON_VIEW_SRV);
}

SIZE_T APIENTRY
tritonCalcPrivateRenderTargetViewSize_WDDM2_0(D3D10DDI_HDEVICE hDev,
                                              const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_RTVIEW);
}

void APIENTRY
tritonCreateRenderTargetView_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                                     const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *pArgs,
                                     D3D10DDI_HRENDERTARGETVIEW hRTV,
                                     D3D10DDI_HRTRENDERTARGETVIEW hRTRTV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RTVIEW   v  = (PTRITON_RTVIEW)(hRTV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }

    if (!pD->pDev3) {
        D3D10DDIARG_CREATERENDERTARGETVIEW a = {};
        a.hDrvResource      = pArgs->hDrvResource;
        a.Format            = pArgs->Format;
        a.ResourceDimension = pArgs->ResourceDimension;
        a.Buffer            = pArgs->Buffer;
        a.Tex1D             = pArgs->Tex1D;
        a.Tex2D.MipSlice        = pArgs->Tex2D.MipSlice;
        a.Tex2D.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
        a.Tex2D.ArraySize       = pArgs->Tex2D.ArraySize;
        a.Tex3D             = pArgs->Tex3D;
        a.TexCube           = pArgs->TexCube;
        tritonCreateRenderTargetView(hDevice, &a, hRTV, hRTRTV);
        return;
    }

    v->pResource           = r;
    v->pRTV                = NULL;

    D3D11_RENDER_TARGET_VIEW_DESC1 d = {};
    d.Format = pArgs->Format;
    const BOOL fIsArray = (r->ArraySize > 1);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        d.ViewDimension = D3D11_RTV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MipSlice        = pArgs->Tex1D.MipSlice;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
            d.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (r->SampleDesc.Count > 1) {
            if (fIsArray) {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                d.Texture2DMSArray.ArraySize       = pArgs->Tex2D.ArraySize;
            } else {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (fIsArray) {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pArgs->Tex2D.MipSlice;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
            d.Texture2DArray.PlaneSlice      = pArgs->Tex2D.PlaneSlice;
        } else {
            d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice    = pArgs->Tex2D.MipSlice;
            d.Texture2D.PlaneSlice  = pArgs->Tex2D.PlaneSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
        d.Texture3D.MipSlice    = pArgs->Tex3D.MipSlice;
        d.Texture3D.FirstWSlice = pArgs->Tex3D.FirstW;
        d.Texture3D.WSize       = pArgs->Tex3D.WSize;
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipSlice        = pArgs->TexCube.MipSlice;
        d.Texture2DArray.FirstArraySlice = pArgs->TexCube.FirstArraySlice;
        d.Texture2DArray.ArraySize       = pArgs->TexCube.ArraySize;
        break;
    default:
        TR_LOG("CreateRTV_WDDM2_0: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    ID3D11RenderTargetView1 *pView1 = NULL;
    HRESULT hr = ID3D11Device3_CreateRenderTargetView1(
        pD->pDev3, r->pResource, &d, &pView1);
    if (FAILED(hr)) { TR_LOG("CreateRTV_WDDM2_0: 0x%08lx", hr); pView1 = NULL; tritonSetError(pD, hr); }
    v->pRTV = (ID3D11RenderTargetView *)pView1;
    if (v->pRTV) {
        tritonResourceLinkView(r, &v->link, TRITON_VIEW_RTV);
        tritonResourceNoteOpenedDrawn(pD, r);
    }
}

SIZE_T APIENTRY
tritonCalcPrivateUAVSize_WDDM2_0(D3D10DDI_HDEVICE hDev,
                                 const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_UAVIEW);
}

void APIENTRY
tritonCreateUAV_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                        const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *pArgs,
                        D3D11DDI_HUNORDEREDACCESSVIEW hUAV,
                        D3D11DDI_HRTUNORDEREDACCESSVIEW hRTUAV)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_UAVIEW   v  = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(pArgs->hDrvResource.pDrvPrivate);
    if (!pD || !v || !r || !r->pResource) { tritonSetError(pD, E_INVALIDARG); return; }

    if (!pD->pDev3) {
        D3D11DDIARG_CREATEUNORDEREDACCESSVIEW a = {};
        a.hDrvResource      = pArgs->hDrvResource;
        a.Format            = pArgs->Format;
        a.ResourceDimension = pArgs->ResourceDimension;
        a.Buffer            = pArgs->Buffer;
        a.Tex1D             = pArgs->Tex1D;
        a.Tex2D.MipSlice        = pArgs->Tex2D.MipSlice;
        a.Tex2D.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
        a.Tex2D.ArraySize       = pArgs->Tex2D.ArraySize;
        a.Tex3D             = pArgs->Tex3D;
        tritonCreateUAV(hDevice, &a, hUAV, hRTUAV);
        return;
    }

    v->pResource = r;
    v->pUAV      = NULL;

    D3D11_UNORDERED_ACCESS_VIEW_DESC1 d = {};
    d.Format = pArgs->Format;
    const BOOL fIsArray = (r->ArraySize > 1);
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX:
        d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        d.Buffer.NumElements  = pArgs->Buffer.NumElements;
        d.Buffer.Flags        = pArgs->Buffer.Flags;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (fIsArray) {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
            d.Texture1DArray.MipSlice        = pArgs->Tex1D.MipSlice;
            d.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            d.Texture1DArray.ArraySize       = pArgs->Tex1D.ArraySize;
        } else {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
            d.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE2D:
        if (fIsArray) {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            d.Texture2DArray.MipSlice        = pArgs->Tex2D.MipSlice;
            d.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            d.Texture2DArray.ArraySize       = pArgs->Tex2D.ArraySize;
            d.Texture2DArray.PlaneSlice      = pArgs->Tex2D.PlaneSlice;
        } else {
            d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipSlice    = pArgs->Tex2D.MipSlice;
            d.Texture2D.PlaneSlice  = pArgs->Tex2D.PlaneSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
        d.Texture3D.MipSlice    = pArgs->Tex3D.MipSlice;
        d.Texture3D.FirstWSlice = pArgs->Tex3D.FirstW;
        d.Texture3D.WSize       = pArgs->Tex3D.WSize;
        break;
    default:
        TR_LOG("CreateUAV_WDDM2_0: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    ID3D11UnorderedAccessView1 *pView1 = NULL;
    HRESULT hr = ID3D11Device3_CreateUnorderedAccessView1(
        pD->pDev3, r->pResource, &d, &pView1);
    if (FAILED(hr)) { TR_LOG("CreateUAV_WDDM2_0: 0x%08lx", hr); pView1 = NULL; tritonSetError(pD, hr); }
    v->pUAV = (ID3D11UnorderedAccessView *)pView1;
    if (v->pUAV) tritonResourceLinkView(r, &v->link, TRITON_VIEW_UAV);
}

/* WDDM 2.0 Flush(ContextType, FlushFlags).
 *
 * ContextType is the DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG bit flag, which
 * is NOT value-equal to D3D11_CONTEXT_TYPE at COPY/VIDEO (DDI COPY=4 would
 * cast to VIDEO; DDI VIDEO=8 is out of range); convert via
 * tritonContextFlagToEnum rather than cast. Falls back to the 11.1 flush
 * (ignores ContextType) if Neptune doesn't expose Context3. */
BOOL APIENTRY
tritonFlush_WDDM2_0(D3D10DDI_HDEVICE hDevice, UINT ContextType, UINT FlushFlags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    FD_COUNT(FD_C_FLUSH);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD) return FALSE;
    if (pD->pCtx3) {
        ID3D11DeviceContext3_Flush1(pD->pCtx3, tritonContextFlagToEnum(ContextType), NULL);
        if (tritonCheckDeviceRemoved(pD))
            return FALSE;
        return tritonSharedWait(pD, "flush-wddm2");
    }
    return tritonFlush11_1(hDevice, FlushFlags);
}
