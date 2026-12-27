/* SPDX-License-Identifier: MIT */
/* Which programs wait for the GPU when they flush. The functions above are the
 * driver's own; only the runtime allocation and the image import are skipped. */
#define FMT_BGRA 87u
#define FMT_BC1 71u
static TRITON_DEVICE dev;
static TRITON_RESOURCE res;
static TRITON_RTVIEW view[2];
static int object;
static const char *mode;
static int failed;

static void expect(BOOL ok, const char *what)
{
    if (!ok) failed = 1;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", mode, what);
}

static void start(const char *name)
{
    mode = name;
    memset(&dev, 0, sizeof(dev)); memset(&res, 0, sizeof(res)); memset(view, 0, sizeof(view));
    dev.pDev1 = dev.pCtx1 = &object;
    host_waits = 0; host_is_dwm = FALSE; host_wait_switch = TRUE; host_view_fails = FALSE;
    g_shared_wait_once = 0; g_shared_wait_is_dwm = FALSE;
}

static void create(UINT bind, UINT misc, BOOL primary_desc)
{
    const D3D10DDI_MIPINFO mip = {640, 480, 1};
    const D3D11DDIARG_CREATERESOURCE args = {.pMipInfoList = &mip, .Format = FMT_BGRA, .MipLevels = 1, .ArraySize = 1,
        .BindFlags = bind, .MiscFlags = misc, .SampleDesc = {1, 0}, .pPrimaryDesc = primary_desc ? &object : NULL};
    assert(tritonResourceNeedsExternalMemory(&args));
    cut_create(&dev, &args, (D3D10DDI_HRTRESOURCE){&object}, &res);
    res.pResource = &object;
}

static void open_surface(UINT format, BOOL linear_primary)
{
    const D3D10DDIARG_OPENRESOURCE args = {{7}};
    const D3DDDI_OPENALLOCATIONINFO2 info = {8};
    const D3D11_TEXTURE2D_DESC desc = {D3D11_BIND_SHADER_RESOURCE | (format == FMT_BC1 ? 0u : D3D11_BIND_RENDER_TARGET)};
    res.pResource = &object;
    cut_open(&dev, &res, &args, (D3D10DDI_HRTRESOURCE){&object}, &info, desc, linear_primary, format, 640, 480);
}

static void draw_into(unsigned i)
{
    const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW args = {.hDrvResource = {&res}, .Format = FMT_BGRA,
        .ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D};
    tritonCreateRenderTargetView_WDDM2_0((D3D10DDI_HDEVICE){&dev}, &args, (D3D10DDI_HRENDERTARGETVIEW){&view[i]},
                                         (D3D10DDI_HRTRENDERTARGETVIEW){NULL});
}

/* Waits of one Flush, through each of the three entries. */
static unsigned flush(void)
{
    unsigned before = host_waits, one;
    tritonFlush((D3D10DDI_HDEVICE){&dev});
    one = host_waits - before;
    (void)tritonFlush11_1((D3D10DDI_HDEVICE){&dev}, 0);
    (void)tritonFlush_WDDM2_0((D3D10DDI_HDEVICE){&dev}, 1, 0);
    dev.pCtx3 = &object;
    (void)tritonFlush_WDDM2_0((D3D10DDI_HDEVICE){&dev}, 1, 0);
    dev.pCtx3 = NULL;
    assert(host_waits - before == 4 * one);
    return one;
}

static unsigned release(void)
{
    unsigned before = host_waits;
    tritonReleaseResource((D3D10DDI_HDEVICE){&dev}, (D3D10DDI_HRESOURCE){&res}, NULL);
    return host_waits - before;
}

int main(void)
{
    const UINT draw = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;

    start("composition");
    create(draw, D3D10_DDI_RESOURCE_MISC_SHARED, FALSE);
    expect(flush() == 1 && release() == 1, "a shared surface this device made is finished before the hand-over");
    tritonResourceForgetShared(&dev, &res);
    expect(flush() == 0 && dev.sharedSurfacesLive == 0, "nothing waits once it is gone");

    start("flip");
    create(draw | D3D10_DDI_BIND_PRESENT, 0, TRUE);
    expect(flush() == 0 && release() == 0, "a flip-model swap chain does not wait in the middle of a frame");

    start("open-read");
    open_surface(FMT_BGRA, FALSE);
    expect(flush() == 0 && release() == 0, "a program that only reads an opened surface does not wait");

    start("open-read-bc");
    open_surface(FMT_BC1, FALSE);
    expect(flush() == 0 && release() == 0, "nor for an opened compressed texture, which nobody can draw into");

    for (int wddm2 = 0; wddm2 < 2; ++wddm2) {
        start(wddm2 ? "open-draw-wddm2" : "open-draw");
        dev.pDev3 = wddm2 ? &object : NULL;
        open_surface(FMT_BGRA, FALSE);
        draw_into(0);
        expect(view[0].pRTV != NULL && flush() == 1 && release() == 1,
               "a program that draws into an opened surface finishes before the hand-over");
        draw_into(1);
        expect(dev.sharedSurfacesLive == 1, "two views of one surface count once");
        tritonResourceForgetShared(&dev, &res);
        expect(dev.sharedSurfacesLive == 0 && flush() == 0, "nothing waits once it is gone");

        start(wddm2 ? "open-failed-view-wddm2" : "open-failed-view");
        dev.pDev3 = wddm2 ? &object : NULL;
        open_surface(FMT_BGRA, FALSE);
        host_view_fails = TRUE;
        draw_into(0);
        expect(FAILED(dev.error) && flush() == 0, "a view that could not be made changes nothing");
    }

    start("open-swap-chain");
    open_surface(FMT_BGRA, TRUE);
    draw_into(0);
    expect(flush() == 0 && release() == 0, "an opened swap-chain buffer is left to its presents");

    start("dwm");
    host_is_dwm = TRUE;
    open_surface(FMT_BGRA, FALSE);
    draw_into(0);
    expect(dev.sharedSurfacesLive == 1 && flush() == 0 && release() == 0, "the compositor never waits");

    start("switch-off");
    host_wait_switch = FALSE;
    create(draw, D3D10_DDI_RESOURCE_MISC_SHARED, FALSE);
    expect(dev.sharedSurfacesLive == 1 && flush() == 0 && release() == 0, "AgxwSharedFlushWait = 0 turns the wait off");

    printf("RESULT %s\n", failed ? "FAIL" : "PASS");
    return failed;
}
