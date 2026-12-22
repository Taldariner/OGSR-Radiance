#pragma once

#include "IRenderDetailModel.h"

// GPU grass: the vertices of a model and of the cards (DetailGPU), the instance from the blade pool (deffer_grass_gpu.vs)
inline constexpr D3DVERTEXELEMENT9 dwDeclGPU[]{
    {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
    {0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0},
    D3DDECL_END()
};

class ECORE_API CDetail : public IRender_DetailModel
{
    void LoadGeom();

public:
    ref_geom DetailGeom;
    // GPU grass (DetailManager_GPU.h): details_gpu with the model's texture, the vertices without the instance streams
    ref_shader shader_gpu;
    ref_geom GeomGPU;
    ID3DVertexBuffer* DetailVb{};
    ID3DIndexBuffer* DetailIb{};

    void Optimize() const;

    void Load(IReader* S, LPCSTR texture = nullptr);
    virtual void Unload();

    virtual void transfer(Fmatrix& mXform, fvfVertexOut* vDest, u32 C, u16* iDest, u32 iOffset);
    virtual void transfer(Fmatrix& mXform, fvfVertexOut* vDest, u32 C, u16* iDest, u32 iOffset, float du, float dv);

    virtual ~CDetail();
};
