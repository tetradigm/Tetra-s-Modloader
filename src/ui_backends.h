#pragma once

#include "common.h"
#include "ui_engine.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct IDirect3DDevice9;

namespace tml::uikit {

class Dx11Backend {
public:
    Dx11Backend() = default;
    ~Dx11Backend();

    Dx11Backend(const Dx11Backend&) = delete;
    Dx11Backend& operator=(const Dx11Backend&) = delete;

    bool Init(ID3D11Device* dev, ID3D11DeviceContext* ctx);
    void Shutdown();
    void Render(const DrawData& dd);
    bool IsInitialized() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

class Dx9Backend {
public:
    Dx9Backend() = default;
    ~Dx9Backend();

    Dx9Backend(const Dx9Backend&) = delete;
    Dx9Backend& operator=(const Dx9Backend&) = delete;

    bool Init(IDirect3DDevice9* dev);
    void Shutdown();
    void OnLostDevice();
    bool OnResetDevice();
    void Render(const DrawData& dd);
    bool IsInitialized() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

class GlBackend {
public:
    GlBackend() = default;
    ~GlBackend();

    GlBackend(const GlBackend&) = delete;
    GlBackend& operator=(const GlBackend&) = delete;

    bool Init();
    void Shutdown();
    void Render(const DrawData& dd);
    bool IsInitialized() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace tml::uikit
