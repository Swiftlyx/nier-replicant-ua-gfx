/*
 * Offline test of NierReplicantGFX.dll:
 *   - the D3D11CreateDevice import slot of the game executable (mapped as an image, no game code runs);
 *   - edited shaders compared with the ones tools/gen_shader_edits.py --expected writes, and the
 *     replacement of the game's AO shader by ao_shader.h, with and without a Strength value;
 *   - the wrapped CreatePixelShader / CreateComputeShader on a WARP Direct3D 11 device, and both AO shaders
 *     run on a synthetic depth map;
 *   - compare keys: key names, the game's shader kept next to the fixed one and bound in its place on the
 *     immediate and a deferred context while its group is switched off (the game's AO computed then);
 *   - 10-bit textures and views created at 16 bits;
 *   - supersampling: the patched sites, a run of the render size stub for 1080p, 1440p and 2160p and of the
 *     render size query of the final pass, and the byte patterns NierReplicantFix (Lyall) looks for, with
 *     the plugins applied in either order;
 *   - the movie viewport stub: NierReplicantFix's boxes in output pixels mapped onto targets of the scaled
 *     render size, other targets and the game's own viewports left as they are.
 *
 * Usage: test_gfx.exe <game exe> <folder with orig_*.dxbc and fixed_*.dxbc>
 */
#include "test_common.h"
#include "shader_edits.h"
#include "ao_shader.h"

#define COBJMACROS
#include <d3d11.h>
#include <intrin.h>
#include <math.h>
#include <stdlib.h>

#define RENDER_SIZE    0x7D425Eu
#define RENDER_QUERY   0x8B3163u
#define MOVIE_VIEWPORT 0x7B0197u
#define VIEWPORT_SET   0x79D660u
#define R_MOVIE        0x04u

/* NierReplicantFix "Current Resolution" (mid hook), "Render Resolution" (jb -> jmp) and "HUD: Movies"
 * (mid hook) patterns. */
#define LYALL_CURRENT_AT 0x8B31EBu
#define LYALL_CURRENT    "41 0F ?? ?? F3 0F ?? ?? ?? ?? ?? ?? F3 0F ?? ?? 66 0F ?? ?? ?? ?? 0F 5B ?? F3 0F ?? ?? F3 0F ?? ?? 0F ?? ??"
#define LYALL_RENDER_AT  0x7D4226u
#define LYALL_RENDER     "72 ?? F3 0F ?? ?? ?? ?? ?? ?? F3 0F ?? ?? ?? ?? ?? ?? F3 0F ?? ?? 89 ?? ?? ?? ?? ?? EB ??"
#define LYALL_MOVIES_AT  0x7B0180u
#define LYALL_MOVIES     "F3 0F ?? ?? ?? F3 0F ?? ?? ?? ?? ?? ?? F3 0F ?? ?? ?? F3 0F ?? ?? ?? E8 ?? ?? ?? ?? 33 ??"

typedef void (*Configure_t)(unsigned, int, float, float, int);
typedef unsigned (*Apply_t)(uint8_t *);
typedef uint32_t (*FindImport_t)(uint8_t *, const char *, const char *);
typedef uint8_t *(*PatchShader_t)(const uint8_t *, size_t, unsigned, size_t *, int *);
typedef void (*FreeShader_t)(uint8_t *);
typedef int (*HookDevice_t)(void *);
typedef unsigned (*Patched_t)(void);
typedef int (*HookContext_t)(void *);
typedef void (*Compare_t)(int, unsigned);
typedef unsigned (*ParseKey_t)(const wchar_t *);
typedef HRESULT(STDMETHODCALLTYPE *CreateShader_t)(void *, const void *, SIZE_T, void *, void **);

/* compare groups of nier_gfx.c */
#define G_AO       1u
#define G_FEEDBACK 2u
#define G_DITHER   4u

static Configure_t configure;
static Apply_t apply;
static FindImport_t find_import;
static PatchShader_t patch_shader;
static FreeShader_t free_shader;
static HookDevice_t hook_device;
static Patched_t patched;
static HookContext_t hook_context;
static Compare_t compare;
static ParseKey_t parse_key;

static uint8_t *read_file(const wchar_t *path, size_t *size)
{
    FILE *f;
    uint8_t *buf;
    long n;
    if (_wfopen_s(&f, path, L"rb"))
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)n);
    *size = fread(buf, 1, (size_t)n, f);
    fclose(f);
    return buf;
}

static uint8_t *expected(const wchar_t *dir, const wchar_t *kind, const wchar_t *name, size_t *size)
{
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\%ls_%ls.dxbc", dir, kind, name);
    return read_file(path, size);
}

static void test_shaders(const wchar_t *dir)
{
    WIN32_FIND_DATAW fd;
    wchar_t pattern[MAX_PATH];
    HANDLE h;
    int count = 0;
    printf("2. shader rewriting = Python edits\n");
    swprintf(pattern, MAX_PATH, L"%ls\\orig_*.dxbc", dir);
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        check(0, "expected blobs found");
        return;
    }
    do {
        wchar_t name[MAX_PATH];
        size_t n_orig, n_fixed, n_out = 0;
        uint8_t *orig, *fixed, *out;
        char label[200];
        int index = -1;
        wcsncpy_s(name, MAX_PATH, fd.cFileName + 5, wcslen(fd.cFileName) - 10);   /* orig_<name>.dxbc */
        orig = expected(dir, L"orig", name, &n_orig);
        fixed = expected(dir, L"fixed", name, &n_fixed);
        out = patch_shader(orig, n_orig, FIX_DEFAULT, &n_out, &index);
        snprintf(label, sizeof label, "%ls: %zu -> %zu bytes, same as Python", name, n_orig, n_out);
        check(out && n_out == n_fixed && memcmp(out, fixed, n_fixed) == 0, label);
        check(patch_shader(fixed, n_fixed, FIX_DEFAULT, &n_out, &index) == NULL, "  the fixed shader is not matched again");
        free_shader(out);
        free(orig);
        free(fixed);
        count++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    check(count == (int)(sizeof SHADER_FIXES / sizeof SHADER_FIXES[0]), "every listed shader");
}

static void test_replacement(const wchar_t *dir)
{
    size_t n, n_out = 0;
    uint8_t *orig = expected(dir, L"orig", L"gen_ssao_mask_default_c", &n), *out;
    int index = -1;
    printf("2b. own AO shader\n");
    out = orig ? patch_shader(orig, n, FIX_DEFAULT | FIX_AO_SHADER, &n_out, &index) : NULL;
    check(out && n_out == sizeof AO_SHADER && memcmp(out, AO_SHADER, n_out) == 0 && index == 0,
          "gen_ssao_mask_default_c + FIX_AO_SHADER -> ao_shader.h");
    free_shader(out);

    configure(FIX_DEFAULT | FIX_AO_SHADER, 1, 0.5f, 1.0f, 2160);
    out = orig ? patch_shader(orig, n, FIX_DEFAULT | FIX_AO_SHADER, &n_out, &index) : NULL;
    if (out) {
        float strength;
        memcpy(&strength, out + AO_SHADER_STRENGTH, 4);
        check(n_out == sizeof AO_SHADER && strength == 0.5f && memcmp(out, AO_SHADER, 4) == 0 &&
                  memcmp(out + 4, AO_SHADER + 4, 16) != 0 && memcmp(out + 20, AO_SHADER + 20, AO_SHADER_STRENGTH - 20) == 0 &&
                  memcmp(out + AO_SHADER_STRENGTH + 4, AO_SHADER + AO_SHADER_STRENGTH + 4,
                         sizeof AO_SHADER - AO_SHADER_STRENGTH - 4) == 0,
              "  Strength 0.5: only the strength and the checksum differ");
    } else {
        check(0, "  Strength 0.5: shader made");
    }
    free_shader(out);
    configure(FIX_DEFAULT, 1, 1.0f, 1.0f, 2160);

    check(patch_shader(AO_SHADER, sizeof AO_SHADER, FIX_DEFAULT | FIX_AO_SHADER, &n_out, &index) == NULL,
          "  the own shader is not matched");
    free(orig);
}

/* AO on a 64x64 depth map: a plane facing the camera at view depth 5 and a 16x16 block 0.5 nearer in the
   middle; view radius 1 (11 pixels there), far clip 100. ao gets (AO, depth) per pixel. */
#define AO_N 64
static int in_block(int x, int y)
{
    return x >= 24 && x < 40 && y >= 24 && y < 40;
}

static int run_ao(ID3D11Device *dev, ID3D11ComputeShader *cs, float *ao)
{
    static float depth[AO_N * AO_N];
    float cb[40] = {0};
    const float tan_y = 0.57735f;
    D3D11_TEXTURE2D_DESC td = {0};
    D3D11_SUBRESOURCE_DATA init = {0};
    D3D11_BUFFER_DESC bd = {0};
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Texture2D *dt = NULL, *ot = NULL, *st = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11UnorderedAccessView *uav = NULL;
    ID3D11Buffer *buf = NULL;
    int x, y, ok = 0;

    for (y = 0; y < AO_N; y++)
        for (x = 0; x < AO_N; x++)
            depth[y * AO_N + x] = in_block(x, y) ? 0.045f : 0.05f;
    cb[16] = cb[17] = 100.0f * tan_y;                     /* uv_to_view */
    cb[22] = 100.0f;                                      /* far clip */
    cb[23] = 0.1f;                                        /* near clip */
    cb[24] = cb[25] = cb[28] = cb[29] = (float)AO_N;      /* out and in size */
    cb[26] = cb[27] = cb[30] = cb[31] = 1.0f / AO_N;
    cb[32] = AO_N / 2 / tan_y;                            /* radius_ss */
    cb[33] = 0.1f;                                        /* bias */
    cb[34] = 1.0f;                                        /* intensity */
    cb[35] = -1.0f;                                       /* -1 / r^2 */
    cb[36] = cb[37] = 1.0f;                               /* multiplier, ao_scale */

    ID3D11Device_GetImmediateContext(dev, &ctx);
    td.Width = td.Height = AO_N;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    init.pSysMem = depth;
    init.SysMemPitch = AO_N * 4;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, &init, &dt)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)dt, NULL, &srv)))
        goto done;
    td.Format = DXGI_FORMAT_R32G32_FLOAT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &ot)) ||
        FAILED(ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)ot, NULL, &uav)))
        goto done;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bd.ByteWidth = sizeof cb;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    init.pSysMem = cb;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st)) ||
        FAILED(ID3D11Device_CreateBuffer(dev, &bd, &init, &buf)))
        goto done;
    ID3D11DeviceContext_CSSetShader(ctx, cs, NULL, 0);
    ID3D11DeviceContext_CSSetShaderResources(ctx, 0, 1, &srv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &uav, NULL);
    ID3D11DeviceContext_CSSetConstantBuffers(ctx, 0, 1, &buf);
    ID3D11DeviceContext_Dispatch(ctx, AO_N / 16, AO_N / 16, 1);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)ot);
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m)))
        goto done;
    for (y = 0; y < AO_N; y++)
        memcpy(ao + y * AO_N * 2, (uint8_t *)m.pData + y * m.RowPitch, AO_N * 8);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
    ok = 1;
done:
    if (buf)
        ID3D11Buffer_Release(buf);
    if (st)
        ID3D11Texture2D_Release(st);
    if (uav)
        ID3D11UnorderedAccessView_Release(uav);
    if (ot)
        ID3D11Texture2D_Release(ot);
    if (srv)
        ID3D11ShaderResourceView_Release(srv);
    if (dt)
        ID3D11Texture2D_Release(dt);
    if (ctx)
        ID3D11DeviceContext_Release(ctx);
    return ok;
}

/* occlusion (1 - AO) summed over the plane pixels within 8 pixels of the block */
static float contact(const float *ao)
{
    float sum = 0;
    int x, y;
    for (y = 16; y < 48; y++)
        for (x = 16; x < 48; x++)
            if (!in_block(x, y))
                sum += 1 - ao[(y * AO_N + x) * 2];
    return sum;
}

/* Creates gen_ssao_mask_default_c through the wrapped device with `fixes` and `strength` and runs it. */
static int ao_with(ID3D11Device *dev, const uint8_t *orig, size_t n, unsigned fixes, float strength, float *ao)
{
    ID3D11ComputeShader *cs = NULL;
    int ok;
    configure(fixes, 1, strength, 1.0f, 2160);
    ok = SUCCEEDED(ID3D11Device_CreateComputeShader(dev, orig, n, NULL, &cs)) && run_ao(dev, cs, ao);
    if (cs)
        ID3D11ComputeShader_Release(cs);
    configure(FIX_DEFAULT, 1, 1.0f, 1.0f, 2160);
    return ok;
}

static void test_ao_run(ID3D11Device *dev, const wchar_t *dir)
{
    static float game[AO_N * AO_N * 2], own[AO_N * AO_N * 2], off[AO_N * AO_N * 2], dark[AO_N * AO_N * 2];
    size_t n;
    uint8_t *orig = expected(dir, L"orig", L"gen_ssao_mask_default_c", &n);
    float flat = 1, c_game, c_own;
    int range_ok = 1, depth_ok = 1, i;
    char label[160];
    printf("3b. AO shaders on a synthetic depth map\n");
    if (!orig) {
        check(0, "gen_ssao_mask_default_c found");
        return;
    }
    check(ao_with(dev, orig, n, FIX_DEFAULT, 1.0f, game), "game shader (pattern fix) ran");
    check(ao_with(dev, orig, n, FIX_DEFAULT | FIX_AO_SHADER, 1.0f, own), "own shader ran");
    check(ao_with(dev, orig, n, FIX_DEFAULT | FIX_AO_SHADER, 0.0f, off) &&
              ao_with(dev, orig, n, FIX_DEFAULT | FIX_AO_SHADER, 2.0f, dark),
          "own shader ran with Strength 0 and 2");
    free(orig);
    for (i = 0; i < AO_N * AO_N; i++) {
        int x = i % AO_N, y = i / AO_N;
        float a = own[2 * i], d = own[2 * i + 1];
        if (!(a >= 0 && a <= 1))
            range_ok = 0;
        if (!(fabsf(d - (in_block(x, y) ? 4.5f : 5.0f) / 99.9f) < 1e-5f))
            depth_ok = 0;
        if ((x < 12 || x >= 52 || y < 12 || y >= 52) && a < flat)
            flat = a;
    }
    check(range_ok, "own: AO within 0..1 everywhere");
    check(depth_ok, "own: y = view depth / (far - near)");
    snprintf(label, sizeof label, "own: plane away from the block unshaded, screen edges included (min AO %.4f)", flat);
    check(flat == 1.0f, label);
    c_game = contact(game);
    c_own = contact(own);
    snprintf(label, sizeof label, "own: contact shade around the block %.1f, game %.1f (0.7..1.5x)", c_own, c_game);
    check(c_game > 1 && c_own > 0.7f * c_game && c_own < 1.5f * c_game, label);
    snprintf(label, sizeof label, "Strength 0: no shade (%.2f); Strength 2: darker (%.1f)", contact(off), contact(dark));
    check(contact(off) == 0.0f && contact(dark) > 1.2f * c_own, label);
}

/* The compute (or pixel) shader bound to `ctx` after binding `shader`. */
static void *bound_cs(ID3D11DeviceContext *ctx, ID3D11ComputeShader *shader)
{
    ID3D11ComputeShader *bound = NULL;
    ID3D11DeviceContext_CSSetShader(ctx, shader, NULL, 0);
    ID3D11DeviceContext_CSGetShader(ctx, &bound, NULL, NULL);
    if (bound)
        ID3D11ComputeShader_Release(bound);
    return bound;
}

static void *bound_ps(ID3D11DeviceContext *ctx, ID3D11PixelShader *shader)
{
    ID3D11PixelShader *bound = NULL;
    ID3D11DeviceContext_PSSetShader(ctx, shader, NULL, 0);
    ID3D11DeviceContext_PSGetShader(ctx, &bound, NULL, NULL);
    if (bound)
        ID3D11PixelShader_Release(bound);
    return bound;
}

/* Compare keys: the game's shader is created next to the fixed one and bound in its place while its group
   is switched off. */
static void test_compare(ID3D11Device *dev, const wchar_t *dir)
{
    static float game[AO_N * AO_N * 2], own[AO_N * AO_N * 2], swapped[AO_N * AO_N * 2], back[AO_N * AO_N * 2];
    size_t n_ao, n_blur;
    uint8_t *ao = expected(dir, L"orig", L"gen_ssao_mask_default_c", &n_ao);
    uint8_t *blur = expected(dir, L"orig", L"pfx_feedback_blur_p", &n_blur);
    ID3D11DeviceContext *ctx = NULL, *deferred = NULL;
    ID3D11ComputeShader *fixed = NULL, *plain = NULL;
    ID3D11PixelShader *blur_fixed = NULL, *blur_alone = NULL;
    void *other;
    int ok;

    printf("3c. compare keys\n");
    check(parse_key(L"F7") == VK_F7 && parse_key(L"f12") == VK_F12 && parse_key(L"F24") == VK_F24 &&
              parse_key(L"k") == 'K' && parse_key(L"5") == '5' && parse_key(L"pageup") == VK_PRIOR &&
              parse_key(L"Home") == VK_HOME,
          "key names: F7, f12, F24, k, 5, pageup, Home");
    check(!parse_key(L"") && !parse_key(L"F0") && !parse_key(L"F25") && !parse_key(L"F123") && !parse_key(L"Ctrl") &&
              !parse_key(L"\x0436") && !parse_key(L"F7 "),
          "not keys: empty, F0, F25, F123, Ctrl, a Cyrillic letter, \"F7 \"");
    if (!ao || !blur) {
        check(0, "gen_ssao_mask_default_c and pfx_feedback_blur_p found");
        free(ao);
        free(blur);
        return;
    }

    ID3D11Device_GetImmediateContext(dev, &ctx);
    check(hook_context(ctx) == 1 && hook_context(ctx) == 1, "immediate context wrapped (once)");
    configure(FIX_DEFAULT | FIX_AO_SHADER, 1, 1.0f, 1.0f, 2160);

    compare(0, 0);
    ok = SUCCEEDED(ID3D11Device_CreatePixelShader(dev, blur, n_blur, NULL, &blur_alone));
    compare(1, G_FEEDBACK);
    check(ok && bound_ps(ctx, blur_alone) == blur_alone, "without keys no game shader is kept: fixed blur bound");

    compare(1, 0);
    ok = SUCCEEDED(ID3D11Device_CreateComputeShader(dev, ao, n_ao, NULL, &fixed)) &&
         SUCCEEDED(ID3D11Device_CreatePixelShader(dev, blur, n_blur, NULL, &blur_fixed));
    check(ok, "fixed AO and blur created with keys");
    if (!ok)
        goto done;
    check(bound_cs(ctx, fixed) == fixed && bound_ps(ctx, blur_fixed) == blur_fixed, "all on: fixed shaders bound");
    compare(1, G_FEEDBACK | G_DITHER);
    other = bound_ps(ctx, blur_fixed);
    check(bound_cs(ctx, fixed) == fixed && other && other != blur_fixed,
          "blur and dither off: fixed AO bound, another blur shader bound");
    compare(1, G_AO);
    other = bound_cs(ctx, fixed);
    check(other && other != fixed && bound_ps(ctx, blur_fixed) == blur_fixed,
          "AO off: another AO shader bound, fixed blur bound");

    compare(1, 0);
    configure(0, 1, 1.0f, 1.0f, 2160);
    ok = SUCCEEDED(ID3D11Device_CreateComputeShader(dev, ao, n_ao, NULL, &plain)) && run_ao(dev, plain, game);
    configure(FIX_DEFAULT | FIX_AO_SHADER, 1, 1.0f, 1.0f, 2160);
    ok = ok && run_ao(dev, fixed, own);
    compare(1, G_AO);
    ok = ok && run_ao(dev, fixed, swapped);
    compare(1, 0);
    ok = ok && run_ao(dev, fixed, back);
    check(ok, "AO ran: game shader, fixed on, fixed with AO off, fixed back on");
    check(ok && memcmp(own, game, sizeof game) != 0, "  own AO differs from the game's on the depth map");
    check(ok && memcmp(swapped, game, sizeof game) == 0, "  AO off: the game's AO is computed");
    check(ok && memcmp(back, own, sizeof own) == 0, "  AO back on: own AO again");

    compare(1, G_AO);
    ok = SUCCEEDED(ID3D11Device_CreateDeferredContext(dev, 0, &deferred));
    other = ok ? bound_cs(deferred, fixed) : NULL;
    check(ok && other && other != fixed, "deferred context: another AO shader bound while AO is off");

done:
    compare(0, 0);
    configure(FIX_DEFAULT, 1, 1.0f, 1.0f, 2160);
    if (deferred)
        ID3D11DeviceContext_Release(deferred);
    if (plain)
        ID3D11ComputeShader_Release(plain);
    if (fixed)
        ID3D11ComputeShader_Release(fixed);
    if (blur_fixed)
        ID3D11PixelShader_Release(blur_fixed);
    if (blur_alone)
        ID3D11PixelShader_Release(blur_alone);
    if (ctx)
        ID3D11DeviceContext_Release(ctx);
    free(ao);
    free(blur);
}

static DXGI_FORMAT texture_format(ID3D11Device *dev, DXGI_FORMAT format, int with_data)
{
    D3D11_TEXTURE2D_DESC d = {0}, got = {0};
    D3D11_SUBRESOURCE_DATA init = {0};
    static uint32_t pixels[16 * 16];
    ID3D11Texture2D *tex = NULL;
    d.Width = d.Height = 16;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    init.pSysMem = pixels;
    init.SysMemPitch = 16 * 4;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, with_data ? &init : NULL, &tex)))
        return DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D_GetDesc(tex, &got);
    ID3D11Texture2D_Release(tex);
    return got.Format;
}

static void test_precision(ID3D11Device *dev)
{
    D3D11_TEXTURE2D_DESC d = {0};
    D3D11_RENDER_TARGET_VIEW_DESC rd = {0};
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {0};
    ID3D11Texture2D *tex = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11ShaderResourceView *srv = NULL;
    printf("4. 10-bit colour buffers at 16 bits\n");
    check(texture_format(dev, DXGI_FORMAT_R10G10B10A2_UNORM, 0) == DXGI_FORMAT_R16G16B16A16_UNORM,
          "R10G10B10A2_UNORM render target created as R16G16B16A16_UNORM");
    check(texture_format(dev, DXGI_FORMAT_R10G10B10A2_TYPELESS, 0) == DXGI_FORMAT_R16G16B16A16_TYPELESS,
          "R10G10B10A2_TYPELESS created as R16G16B16A16_TYPELESS");
    check(texture_format(dev, DXGI_FORMAT_R10G10B10A2_UNORM, 1) == DXGI_FORMAT_R10G10B10A2_UNORM,
          "a texture with initial data stays R10G10B10A2_UNORM");
    check(texture_format(dev, DXGI_FORMAT_R8G8B8A8_UNORM, 0) == DXGI_FORMAT_R8G8B8A8_UNORM, "other formats untouched");

    d.Width = d.Height = 16;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Device_CreateTexture2D(dev, &d, NULL, &tex);
    rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    check(tex && SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tex, &rd, &rtv)),
          "RTV naming R10G10B10A2_UNORM on it created");
    sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    check(tex && SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, &sd, &srv)),
          "SRV naming R10G10B10A2_UNORM on it created");

    configure(FIX_DEFAULT, 0, 1.0f, 1.0f, 0);
    check(texture_format(dev, DXGI_FORMAT_R10G10B10A2_UNORM, 0) == DXGI_FORMAT_R10G10B10A2_UNORM,
          "HighPrecision = 0: stays R10G10B10A2_UNORM");
    configure(FIX_DEFAULT, 1, 1.0f, 2.0f, 2160);
}

static void test_device(const wchar_t *dir)
{
    ID3D11Device *dev = NULL;
    void **vt;
    void *shader = NULL;
    size_t n;
    uint8_t *cs, *ps, *ps_fixed;
    HRESULT hr;
    printf("3. wrapped shader creation on a WARP device\n");
    configure(FIX_DEFAULT, 1, 1.0f, 1.0f, 2160);
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, NULL);
    check(SUCCEEDED(hr), "WARP device");
    if (FAILED(hr))
        return;
    check(hook_device(dev) == 1 && hook_device(dev) == 1, "device hooked (once)");
    vt = *(void ***)dev;
    cs = expected(dir, L"orig", L"gen_ssao_mask_default_c", &n);
    hr = ((CreateShader_t)vt[18])(dev, cs, n, NULL, &shader);
    check(SUCCEEDED(hr) && shader && (patched() & 1), "CreateComputeShader(gen_ssao_mask_default_c): rewritten, created");
    ps_fixed = expected(dir, L"fixed", L"pfx_hbao_default_p", &n);
    hr = ((CreateShader_t)vt[15])(dev, ps_fixed, n, NULL, &shader);
    check(SUCCEEDED(hr) && patched() == 1, "CreatePixelShader(unknown shader): passed through");
    ps = expected(dir, L"orig", L"pfx_hbao_default_p", &n);
    hr = ((CreateShader_t)vt[15])(dev, ps, n, NULL, &shader);
    check(SUCCEEDED(hr) && patched() == 3, "CreatePixelShader(pfx_hbao_default_p): rewritten, created");
    free(cs);
    free(ps);
    free(ps_fixed);
    test_ao_run(dev, dir);
    test_compare(dev, dir);
    test_precision(dev);
}

/* thunk(display, stub): rbx = display, call stub, return r8 (the render size it reloads) */
static uint64_t run_stub(uint8_t *stub, uint32_t w, uint32_t h, uint32_t *out_w, uint32_t *out_h)
{
    static const uint8_t code[] = {0x53, 0x48, 0x89, 0xCB, 0x48, 0x83, 0xEC, 0x20, 0xFF, 0xD2,
                                   0x4C, 0x89, 0xC0, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3};
    typedef uint64_t (*Thunk_t)(uint8_t *, uint8_t *);
    static uint8_t *thunk, *display;
    uint64_t r8;
    if (!thunk) {
        thunk = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        display = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        memcpy(thunk, code, sizeof code);
    }
    memcpy(display + 0x174, &w, 4);
    memcpy(display + 0x178, &h, 4);
    r8 = ((Thunk_t)thunk)(display, stub);
    memcpy(out_w, display + 0x174, 4);
    memcpy(out_h, display + 0x178, 4);
    return r8;
}

/* Byte pattern with ?? wildcards, as NierReplicantFix writes them. */
static int pattern_at(const uint8_t *p, const char *pattern)
{
    for (; pattern[0] && pattern[1]; pattern += pattern[2] ? 3 : 2, p++) {
        unsigned v;
        if (pattern[0] == '?')
            continue;
        sscanf_s(pattern, "%2x", &v);
        if (*p != (uint8_t)v)
            return 0;
    }
    return 1;
}

/* Writes hex bytes into the mapped image, as another plugin would patch the code. */
static void write_code(uint8_t *at, const char *hex)
{
    size_t n = strlen(hex) / 2, i;
    DWORD old;
    VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old);
    for (i = 0; i < n; i++) {
        unsigned v;
        sscanf_s(hex + 2 * i, "%2x", &v);
        at[i] = (uint8_t)v;
    }
    VirtualProtect(at, n, old, &old);
}

/* What the movie stub passed on to exe+0x79D660 (replaced by movie_recorder in the test). */
static struct {
    void *list;
    uint32_t count;
    D3D11_VIEWPORT vp;
    int aligned;
} g_rec;

static void movie_recorder(void *list, uint32_t count, const D3D11_VIEWPORT *vp)
{
    g_rec.list = list;
    g_rec.count = count;
    g_rec.vp = *vp;
    g_rec.aligned = ((uintptr_t)_AddressOfReturnAddress() & 15) == 8;
}

/*
 * thunk(movie stub, viewport, w, h) as exe+0x7B0140 calls exe+0x79D660: ebx = w, edi = h, r8 = viewport,
 * rcx = a sentinel command list, edx = 1. Returns rbx << 32 | rdi after the call.
 */
static uint64_t run_movie_stub(uint8_t *movie, D3D11_VIEWPORT *vp, uint32_t w, uint32_t h)
{
    static const uint8_t code[] = {0x53, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x41, 0x8B, 0xD8, 0x41, 0x8B, 0xF9,
                                   0x48, 0x8B, 0xC1, 0x4C, 0x8B, 0xC2,
                                   0x48, 0xB9, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
                                   0xBA, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xD0,
                                   0x48, 0x8B, 0xC3, 0x48, 0xC1, 0xE0, 0x20, 0x48, 0x09, 0xF8,
                                   0x48, 0x83, 0xC4, 0x28, 0x5F, 0x5B, 0xC3};
    typedef uint64_t (*Thunk_t)(uint8_t *, D3D11_VIEWPORT *, uint32_t, uint32_t);
    static uint8_t *thunk;
    if (!thunk) {
        thunk = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        memcpy(thunk, code, sizeof code);
    }
    memset(&g_rec, 0, sizeof g_rec);
    return ((Thunk_t)thunk)(movie, vp, w, h);
}

/*
 * 5c. The movie stub with NierReplicantFix's "HUD: Movies" boxes: fit size and RenderScale (the render size
 * stub sets the scaled size), target size, viewport in, viewport expected.
 */
static void test_movie(uint8_t *stub)
{
    static const struct {
        uint32_t fit[2];
        float scale;
        int max_height;
        uint32_t target[2];
        float in[4], out[4];
        const char *what;
    } cases[] = {
        {{1920, 1080}, 1.5f, 2160, {2880, 1620}, {0, 0, 2880, 1080}, {0, 0, 2880, 1620}, "16:9, box from the output height"},
        {{1920, 1080}, 1.5f, 2160, {2880, 1620}, {0, 0, 2880, 1620}, {0, 0, 2880, 1620}, "16:9, game viewport kept"},
        {{1920, 1080}, 1.5f, 2160, {1920, 1080}, {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, "video texture 1920x1080 kept"},
        {{1920, 1080}, 1.5f, 2160, {3840, 2160}, {0, 0, 3840, 1080}, {0, 0, 3840, 1080}, "video texture 3840x2160 kept"},
        {{2560, 1080}, 1.5f, 2160, {3840, 1620}, {320, 0, 1920, 1620}, {480, 0, 2880, 1620}, "21:9, pillarboxed"},
        {{1920, 1200}, 1.5f, 2160, {2880, 1800}, {0, 60, 2880, 1080}, {0, 90, 2880, 1620}, "16:10, letterboxed"},
        {{1600, 1200}, 1.5f, 2160, {2400, 1800}, {0, 150, 2400, 900}, {0, 225, 2400, 1350}, "4:3, letterboxed"},
        {{1920, 1080}, 2.0f, 2160, {3840, 2160}, {0, 0, 3840, 1080}, {0, 0, 3840, 2160}, "RenderScale 2.0"},
        {{2560, 1440}, 2.0f, 2160, {3840, 2160}, {0, 0, 3840, 1440}, {0, 0, 3840, 2160}, "1440p, capped at 2160"},
        {{3840, 2160}, 1.5f, 2160, {3840, 2160}, {0, 0, 3840, 1080}, {0, 0, 3840, 1080}, "2160p kept: no scaled size"},
    };
    uint8_t *movie = stub + 0x60, *set;
    size_t i;
    printf("5c. movie viewport stub (NierReplicantFix \"HUD: Movies\" boxes)\n");
    memcpy(&set, stub + 0x90, sizeof set);
    *(void **)(stub + 0x90) = (void *)movie_recorder;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        D3D11_VIEWPORT vp = {cases[i].in[0], cases[i].in[1], cases[i].in[2], cases[i].in[3], 0.0f, 1.0f};
        uint32_t w, h;
        uint64_t regs;
        char label[200];
        configure(FIX_DEFAULT, 1, 1.0f, cases[i].scale, cases[i].max_height);
        run_stub(stub, cases[i].fit[0], cases[i].fit[1], &w, &h);
        regs = run_movie_stub(movie, &vp, cases[i].target[0], cases[i].target[1]);
        snprintf(label, sizeof label, "%s: %.0f,%.0f %.0fx%.0f -> %.0f,%.0f %.0fx%.0f on %ux%u", cases[i].what,
                 cases[i].in[0], cases[i].in[1], cases[i].in[2], cases[i].in[3], g_rec.vp.TopLeftX,
                 g_rec.vp.TopLeftY, g_rec.vp.Width, g_rec.vp.Height, cases[i].target[0], cases[i].target[1]);
        check(g_rec.vp.TopLeftX == cases[i].out[0] && g_rec.vp.TopLeftY == cases[i].out[1] &&
                  g_rec.vp.Width == cases[i].out[2] && g_rec.vp.Height == cases[i].out[3] &&
                  g_rec.vp.MinDepth == 0.0f && g_rec.vp.MaxDepth == 1.0f, label);
        check(g_rec.list == (void *)0x1122334455667788ull && g_rec.count == 1 && g_rec.aligned &&
                  regs == ((uint64_t)cases[i].target[0] << 32 | cases[i].target[1]),
              "  rcx, edx, rbx, rdi kept; rsp 8 mod 16 at exe+0x79D660");
    }
    *(void **)(stub + 0x90) = (void *)set;
    configure(FIX_DEFAULT, 1, 1.0f, 2.0f, 2160);
}

static void test_ssaa(const wchar_t *exe)
{
    static const uint32_t cases[][4] = {{1920, 1080, 3840, 2160}, {2560, 1440, 3840, 2160}, {3840, 2160, 3840, 2160}};
    typedef int32_t *(*Query_t)(uint8_t *, int32_t *);
    uint8_t *base, *stub, *display;
    Query_t query;
    unsigned r;
    int i;
    printf("5. supersampling, RenderScale 2.0, MaxRenderHeight 2160\n");
    base = map_image(exe);
    configure(FIX_DEFAULT, 1, 1.0f, 2.0f, 2160);
    r = apply(base);
    printf("  result 0x%x\n", r);
    check((r & 7) == 7 && !(r >> 16), "ssaa and movie viewport applied, D3D11CreateDevice import redirected");
    check(base[RENDER_SIZE] == 0xE8 && bytes_are(base + RENDER_SIZE + 5, "909090909090"), "render size: call stub + 6 nops");
    check(base[RENDER_QUERY] == 0xE8 && call_target(base + RENDER_QUERY) == call_target(base + RENDER_SIZE) + 0x50,
          "final pass: render size query -> stub+0x50");
    check(base[MOVIE_VIEWPORT] == 0xE8 && call_target(base + MOVIE_VIEWPORT) == call_target(base + RENDER_SIZE) + 0x60 &&
              *(uint8_t **)(call_target(base + RENDER_SIZE) + 0x90) == base + VIEWPORT_SET,
          "movie viewport: call exe+0x79D660 -> stub+0x60, which goes on to exe+0x79D660");
    check(bytes_are(base + LYALL_MOVIES_AT, "f30f1140e0f30f100503ef5900f30f1140ecf30f1148e4") &&
              bytes_are(base + MOVIE_VIEWPORT + 5, "33c0"), "movie viewport: only the rel32 of the call changed");
    check(pattern_at(base + LYALL_CURRENT_AT, LYALL_CURRENT) && pattern_at(base + LYALL_RENDER_AT, LYALL_RENDER) &&
              pattern_at(base + LYALL_MOVIES_AT, LYALL_MOVIES), "NierReplicantFix patterns still match");
    stub = call_target(base + RENDER_SIZE);
    query = (Query_t)call_target(base + RENDER_QUERY);
    display = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    for (i = 0; i < 3; i++) {
        uint32_t w, h;
        int32_t out[2] = {0, 0};
        uint64_t r8 = run_stub(stub, cases[i][0], cases[i][1], &w, &h);
        char label[120];
        snprintf(label, sizeof label, "stub: %ux%u -> %ux%u, r8 = new size", cases[i][0], cases[i][1], w, h);
        check(w == cases[i][2] && h == cases[i][3] && r8 == ((uint64_t)h << 32 | w), label);
        memcpy(display + 0x174, &w, 4);
        memcpy(display + 0x178, &h, 4);
        query(display, out);
        snprintf(label, sizeof label, "query: %ux%u -> %dx%d (size before scaling)", w, h, out[0], out[1]);
        check(out[0] == (int32_t)cases[i][0] && out[1] == (int32_t)cases[i][1], label);
    }
    {
        static const int32_t other[2] = {1280, 720};   /* not the size the stub stored */
        uint32_t w, h;
        int32_t out[2] = {0, 0};
        run_stub(stub, 1920, 1080, &w, &h);
        memcpy(display + 0x174, other, sizeof other);
        check(query(display, out) == out && out[0] == 1280 && out[1] == 720, "query: any other size passes through");
    }
    VirtualFree(display, 0, MEM_RELEASE);
    test_movie(stub);
    FreeLibrary((HMODULE)base);

    printf("5b. NierReplicantFix applied first (jb -> jmp at 0x7D4226, mid hook jumps at 0x8B31EB and 0x7B0180)\n");
    base = map_image(exe);
    write_code(base + LYALL_RENDER_AT, "eb1a");
    write_code(base + LYALL_CURRENT_AT, "e900000000");
    write_code(base + LYALL_MOVIES_AT, "e900000000");
    r = apply(base);
    check((r & 1) && (r & R_MOVIE) && !(r >> 16), "ssaa and movie viewport applied next to NierReplicantFix (5-byte jump)");
    FreeLibrary((HMODULE)base);
    base = map_image(exe);
    write_code(base + LYALL_MOVIES_AT, "ff25000000000000000000000000" "90909090");
    r = apply(base);
    check((r & R_MOVIE) && !(r >> 16) && call_target(base + MOVIE_VIEWPORT) == call_target(base + RENDER_SIZE) + 0x60,
          "movie viewport applied next to a 14-byte jump at 0x7B0180");
    FreeLibrary((HMODULE)base);

    printf("5d. another mod at exe+0x7B0197\n");
    base = map_image(exe);
    write_code(base + MOVIE_VIEWPORT, "e900000000");
    r = apply(base);
    check((r & 1) && !(r & R_MOVIE) && (r >> 16) == R_MOVIE && bytes_are(base + MOVIE_VIEWPORT, "e900000000"),
          "ssaa applied, movie viewport skipped, its call left alone");
    FreeLibrary((HMODULE)base);

    printf("6. supersampling off (RenderScale 1.0)\n");
    base = map_image(exe);
    configure(FIX_DEFAULT, 1, 1.0f, 1.0f, 2160);
    r = apply(base);
    check(!(r & 1) && !(r & R_MOVIE) && bytes_are(base + RENDER_SIZE, "488d4b284c8b8374010000") &&
              bytes_are(base + RENDER_QUERY, "e87805f2ff") && bytes_are(base + MOVIE_VIEWPORT, "e8c4d4feff"),
          "ssaa and movie viewport sites unchanged");
    FreeLibrary((HMODULE)base);
}

int wmain(int argc, wchar_t **argv)
{
    HMODULE gfx;
    uint8_t *base;
    if (argc < 3) {
        printf("usage: test_gfx <original exe> <expected shaders folder>\n");
        return 2;
    }
    gfx = LoadLibraryW(L"NierReplicantGFX.dll");
    if (!gfx) {
        printf("NierReplicantGFX.dll not found\n");
        return 2;
    }
    configure = (Configure_t)GetProcAddress(gfx, "NierGFX_Configure");
    apply = (Apply_t)GetProcAddress(gfx, "NierGFX_Apply");
    find_import = (FindImport_t)GetProcAddress(gfx, "NierGFX_FindImport");
    patch_shader = (PatchShader_t)GetProcAddress(gfx, "NierGFX_PatchShader");
    free_shader = (FreeShader_t)GetProcAddress(gfx, "NierGFX_FreeShader");
    hook_device = (HookDevice_t)GetProcAddress(gfx, "NierGFX_HookDevice");
    patched = (Patched_t)GetProcAddress(gfx, "NierGFX_PatchedShaders");
    hook_context = (HookContext_t)GetProcAddress(gfx, "NierGFX_HookContext");
    compare = (Compare_t)GetProcAddress(gfx, "NierGFX_Compare");
    parse_key = (ParseKey_t)GetProcAddress(gfx, "NierGFX_ParseKey");
    if (!configure || !apply || !find_import || !patch_shader || !free_shader || !hook_device || !patched ||
        !hook_context || !compare || !parse_key) {
        printf("NierReplicantGFX.dll exports missing\n");
        return 2;
    }

    printf("1. D3D11CreateDevice import\n");
    base = map_image(argv[1]);
    check(base && find_import(base, "D3D11.dll", "D3D11CreateDevice") == 0xAB8780, "IAT slot exe+0xAB8780");
    check(base && find_import(base, "d3d11.dll", "D3D11CreateDeviceAndSwapChain") == 0, "absent import -> 0");
    FreeLibrary((HMODULE)base);

    test_shaders(argv[2]);
    test_replacement(argv[2]);
    test_device(argv[2]);
    test_ssaa(argv[1]);
    return summary();
}
