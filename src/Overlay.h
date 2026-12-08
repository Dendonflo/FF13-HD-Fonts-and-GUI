#pragma once

// ---------------------------------------------------------------------------
// StartupOverlay — draws a short-lived on-screen text banner (e.g. announcing
// the mod and its toggle hotkey) that fades out after a few seconds.
//
// No D3DX dependency: this project deliberately does not link d3dx9.lib (see
// IDirect3DDevice9Proxy::QueryInterface — d3dx9_43.dll raw-casts the device
// assuming a stock vtable, and LR's D3D9Ex path may not even load it). Text
// is rasterized once via GDI into a system-memory DIB, uploaded to a
// D3DPOOL_MANAGED texture, and drawn as a screen-space textured quad with
// DrawPrimitiveUP — no vertex buffer, no D3DX.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <d3d9.h>
#include <string>
#include <cstdint>

#include "spdlog/spdlog.h"

class StartupOverlay {
public:
    // Arms the overlay to appear on the next Draw() calls. Safe to call
    // before any device exists -- Draw() lazily creates the texture.
    void Show(std::wstring text, DWORD durationMs = 5000, DWORD fadeMs = 1000)
    {
        spdlog::info("HDTextures: overlay armed ({} ms + {} ms fade)", durationMs, fadeMs);
        m_text       = std::move(text);
        m_durationMs = durationMs;
        m_fadeMs     = fadeMs;
        m_active     = true;
        m_started    = false; // countdown starts on the first real Draw(), not here --
                              // Show() runs at DLL load, well before the game has even
                              // created a device, let alone rendered a frame.
    }

    bool IsActive() const { return m_active; }

    // Call once per frame from inside a BeginScene/EndScene bracket (draw
    // calls are only valid there). Handles its own fade-out and cleanup.
    void Draw(IDirect3DDevice9* pDevice)
    {
        if (!m_active) return;

        if (!m_started) {
            m_started   = true;
            m_startTick = GetTickCount();
            spdlog::info("HDTextures: overlay Draw() first invoked");
        }

        const DWORD elapsed = GetTickCount() - m_startTick;
        if (elapsed >= m_durationMs + m_fadeMs) {
            spdlog::info("HDTextures: overlay finished (elapsed={} ms)", elapsed);
            m_active = false;
            ReleaseTexture();
            return;
        }

        if (!m_texture && !CreateTextTexture(pDevice)) {
            spdlog::warn("HDTextures: overlay texture creation failed, disabling overlay");
            m_active = false;
            return;
        }

        float alpha = 1.0f;
        if (elapsed > m_durationMs)
            alpha = 1.0f - float(elapsed - m_durationMs) / float(m_fadeMs);

        DrawQuad(pDevice, alpha);
    }

private:
    struct Vertex {
        float x, y, z, rhw;
        D3DCOLOR color;
        float u, v;
    };
    static const DWORD kFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

    static UINT NextPow2(UINT v)
    {
        UINT p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    // Renders m_text via GDI (grayscale AA, no ClearType) onto a black DIB,
    // then uploads it as an A8R8G8B8 texture using the glyph luminance as
    // alpha (white text, so RGB stays 0xFFFFFF everywhere).
    bool CreateTextTexture(IDirect3DDevice9* pDevice)
    {
        HDC hdc = CreateCompatibleDC(nullptr);
        if (!hdc) return false;

        HFONT font = CreateFontW(
            28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        HFONT oldFont = font ? (HFONT)SelectObject(hdc, font) : nullptr;

        RECT measured = {0, 0, 0, 0};
        DrawTextW(hdc, m_text.c_str(), -1, &measured,
                  DT_CALCRECT | DT_NOPREFIX | DT_SINGLELINE);

        const int padX = 16, padY = 10;
        const UINT textW = static_cast<UINT>(measured.right - measured.left) + padX * 2;
        const UINT textH = static_cast<UINT>(measured.bottom - measured.top) + padY * 2;
        const UINT potW  = NextPow2(textW);
        const UINT potH  = NextPow2(textH);

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = static_cast<LONG>(potW);
        bmi.bmiHeader.biHeight      = -static_cast<LONG>(potH); // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbmp || !bits) {
            if (oldFont) SelectObject(hdc, oldFont);
            if (font) DeleteObject(font);
            DeleteDC(hdc);
            return false;
        }
        HBITMAP oldBmp = (HBITMAP)SelectObject(hdc, hbmp);

        RECT full = {0, 0, static_cast<LONG>(potW), static_cast<LONG>(potH)};
        FillRect(hdc, &full, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetTextColor(hdc, RGB(255, 255, 255));
        SetBkMode(hdc, TRANSPARENT);
        RECT textRect = {padX, padY, static_cast<LONG>(textW), static_cast<LONG>(textH)};
        DrawTextW(hdc, m_text.c_str(), -1, &textRect,
                  DT_LEFT | DT_TOP | DT_NOPREFIX | DT_SINGLELINE);

        HRESULT hr = pDevice->CreateTexture(potW, potH, 1, 0, D3DFMT_A8R8G8B8,
                                            D3DPOOL_MANAGED, &m_texture, nullptr);
        if (SUCCEEDED(hr) && m_texture) {
            D3DLOCKED_RECT locked;
            if (SUCCEEDED(m_texture->LockRect(0, &locked, nullptr, 0))) {
                const uint8_t* src = static_cast<const uint8_t*>(bits);
                uint8_t* dst = static_cast<uint8_t*>(locked.pBits);
                for (UINT row = 0; row < potH; ++row) {
                    const uint32_t* srcPx = reinterpret_cast<const uint32_t*>(src + row * potW * 4);
                    uint32_t* dstPx = reinterpret_cast<uint32_t*>(dst + row * locked.Pitch);
                    for (UINT col = 0; col < potW; ++col) {
                        const uint8_t lum = static_cast<uint8_t>(srcPx[col] & 0xFF);
                        dstPx[col] = (static_cast<uint32_t>(lum) << 24) | 0x00FFFFFFu;
                    }
                }
                m_texture->UnlockRect(0);
            }
        } else {
            spdlog::warn("HDTextures: overlay CreateTexture failed hr=0x{:08x}", (unsigned)hr);
        }

        SelectObject(hdc, oldBmp);
        DeleteObject(hbmp);
        if (oldFont) SelectObject(hdc, oldFont);
        if (font) DeleteObject(font);
        DeleteDC(hdc);

        if (!m_texture) return false;

        m_texW = textW;
        m_texH = textH;
        m_uMax = float(textW) / float(potW);
        m_vMax = float(textH) / float(potH);
        spdlog::info("HDTextures: overlay texture created {}x{} (pot {}x{})", textW, textH, potW, potH);
        return true;
    }

    void DrawQuad(IDirect3DDevice9* pDevice, float alpha)
    {
        D3DVIEWPORT9 vp;
        HRESULT hrVp = pDevice->GetViewport(&vp);
        if (FAILED(hrVp) || vp.Width == 0) {
            static bool loggedVpFail = false;
            if (!loggedVpFail) {
                loggedVpFail = true;
                spdlog::warn("HDTextures: overlay GetViewport failed hr=0x{:08x} width={}",
                             (unsigned)hrVp, vp.Width);
            }
            return;
        }

        static bool loggedFirstQuad = false;
        if (!loggedFirstQuad) {
            loggedFirstQuad = true;
            spdlog::info("HDTextures: overlay first quad drawn, viewport {}x{}, tex {}x{}, alpha={:.2f}",
                         vp.Width, vp.Height, m_texW, m_texH, alpha);
        }

        const float x = (float(vp.Width) - float(m_texW)) * 0.5f;
        const float y = 20.0f;
        const D3DCOLOR color = D3DCOLOR_ARGB(static_cast<int>(alpha * 255.0f), 255, 255, 255);

        // 0.5px offset: D3D9 texel/pixel center convention for pretransformed verts.
        const Vertex verts[4] = {
            { x - 0.5f,          y - 0.5f,          0.0f, 1.0f, color, 0.0f,   0.0f   },
            { x + m_texW - 0.5f, y - 0.5f,          0.0f, 1.0f, color, m_uMax, 0.0f   },
            { x - 0.5f,          y + m_texH - 0.5f, 0.0f, 1.0f, color, 0.0f,   m_vMax },
            { x + m_texW - 0.5f, y + m_texH - 0.5f, 0.0f, 1.0f, color, m_uMax, m_vMax },
        };

        // Backdrop: a flat black quad (same footprint as the text quad, which
        // already has GDI padding baked in) so the banner stays legible over
        // the game's white loading/transition screens. Kept at half the text's
        // alpha so it fades out in step with the text instead of separately.
        const D3DCOLOR bgColor = D3DCOLOR_ARGB(static_cast<int>(alpha * 0.5f * 255.0f), 0, 0, 0);
        const Vertex bgVerts[4] = {
            { x - 0.5f,          y - 0.5f,          0.0f, 1.0f, bgColor, 0.0f, 0.0f },
            { x + m_texW - 0.5f, y - 0.5f,          0.0f, 1.0f, bgColor, 0.0f, 0.0f },
            { x - 0.5f,          y + m_texH - 0.5f, 0.0f, 1.0f, bgColor, 0.0f, 0.0f },
            { x + m_texW - 0.5f, y + m_texH - 0.5f, 0.0f, 1.0f, bgColor, 0.0f, 0.0f },
        };

        IDirect3DBaseTexture9* oldTex = nullptr;
        pDevice->GetTexture(0, &oldTex);
        DWORD oldFVF = 0;         pDevice->GetFVF(&oldFVF);
        DWORD oldBlendEnable = 0; pDevice->GetRenderState(D3DRS_ALPHABLENDENABLE, &oldBlendEnable);
        DWORD oldSrcBlend = 0;    pDevice->GetRenderState(D3DRS_SRCBLEND, &oldSrcBlend);
        DWORD oldDestBlend = 0;   pDevice->GetRenderState(D3DRS_DESTBLEND, &oldDestBlend);
        DWORD oldZEnable = 0;     pDevice->GetRenderState(D3DRS_ZENABLE, &oldZEnable);
        DWORD oldAlphaTest = 0;   pDevice->GetRenderState(D3DRS_ALPHATESTENABLE, &oldAlphaTest);
        DWORD oldCull = 0;        pDevice->GetRenderState(D3DRS_CULLMODE, &oldCull);
        DWORD oldColorOp = 0, oldColorArg1 = 0, oldColorArg2 = 0;
        pDevice->GetTextureStageState(0, D3DTSS_COLOROP,   &oldColorOp);
        pDevice->GetTextureStageState(0, D3DTSS_COLORARG1, &oldColorArg1);
        pDevice->GetTextureStageState(0, D3DTSS_COLORARG2, &oldColorArg2);
        DWORD oldAlphaOp = 0, oldAlphaArg1 = 0, oldAlphaArg2 = 0;
        pDevice->GetTextureStageState(0, D3DTSS_ALPHAOP,   &oldAlphaOp);
        pDevice->GetTextureStageState(0, D3DTSS_ALPHAARG1, &oldAlphaArg1);
        pDevice->GetTextureStageState(0, D3DTSS_ALPHAARG2, &oldAlphaArg2);
        DWORD oldMinFilter = 0, oldMagFilter = 0;
        pDevice->GetSamplerState(0, D3DSAMP_MINFILTER, &oldMinFilter);
        pDevice->GetSamplerState(0, D3DSAMP_MAGFILTER, &oldMagFilter);
        // A bound vertex/pixel shader overrides FVF and the fixed-function
        // texture-stage states entirely. The game's last draw call before our
        // Present hook fires may still have one bound (FF13 rebinds pixel
        // shaders constantly via DoFFixer) -- clear both so our draw actually
        // goes through the fixed-function pipeline we're configuring below.
        IDirect3DVertexShader9* oldVS = nullptr; pDevice->GetVertexShader(&oldVS);
        IDirect3DPixelShader9*  oldPS = nullptr; pDevice->GetPixelShader(&oldPS);
        pDevice->SetVertexShader(nullptr);
        pDevice->SetPixelShader(nullptr);

        pDevice->SetFVF(kFVF);
        pDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        pDevice->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        pDevice->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        pDevice->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        pDevice->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        pDevice->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

        // Backdrop quad: no texture bound, color/alpha come straight from the
        // vertex diffuse.
        pDevice->SetTexture(0, nullptr);
        pDevice->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        pDevice->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        pDevice->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, bgVerts, sizeof(Vertex));

        // Text quad: modulate the glyph texture's alpha by the vertex diffuse.
        pDevice->SetTexture(0, m_texture);
        pDevice->SetTextureStageState(0, D3DTSS_COLOROP,   D3DTOP_MODULATE);
        pDevice->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        pDevice->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAOP,   D3DTOP_MODULATE);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        pDevice->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(Vertex));

        pDevice->SetVertexShader(oldVS);
        if (oldVS) oldVS->Release();
        pDevice->SetPixelShader(oldPS);
        if (oldPS) oldPS->Release();
        pDevice->SetTexture(0, oldTex);
        if (oldTex) oldTex->Release();
        pDevice->SetFVF(oldFVF);
        pDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, oldBlendEnable);
        pDevice->SetRenderState(D3DRS_SRCBLEND, oldSrcBlend);
        pDevice->SetRenderState(D3DRS_DESTBLEND, oldDestBlend);
        pDevice->SetRenderState(D3DRS_ZENABLE, oldZEnable);
        pDevice->SetRenderState(D3DRS_ALPHATESTENABLE, oldAlphaTest);
        pDevice->SetRenderState(D3DRS_CULLMODE, oldCull);
        pDevice->SetTextureStageState(0, D3DTSS_COLOROP,   oldColorOp);
        pDevice->SetTextureStageState(0, D3DTSS_COLORARG1, oldColorArg1);
        pDevice->SetTextureStageState(0, D3DTSS_COLORARG2, oldColorArg2);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAOP,   oldAlphaOp);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAARG1, oldAlphaArg1);
        pDevice->SetTextureStageState(0, D3DTSS_ALPHAARG2, oldAlphaArg2);
        pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, oldMinFilter);
        pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, oldMagFilter);
    }

    void ReleaseTexture()
    {
        if (m_texture) { m_texture->Release(); m_texture = nullptr; }
    }

    std::wstring       m_text;
    DWORD              m_startTick  = 0;
    bool               m_started    = false;
    DWORD              m_durationMs = 5000;
    DWORD              m_fadeMs     = 1000;
    bool               m_active     = false;
    IDirect3DTexture9* m_texture    = nullptr;
    UINT               m_texW       = 0;
    UINT               m_texH       = 0;
    float              m_uMax       = 1.0f;
    float              m_vMax       = 1.0f;
};
