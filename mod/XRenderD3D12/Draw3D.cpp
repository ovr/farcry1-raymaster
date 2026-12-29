// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Draw3D.cpp
//	Description: Drawing the render items of EF_EndEf3D.
//
//	Each item is a render element with an object, a shader (its draw class,
//	Shader.h) and resources. The sky (CRESky) is drawn as the sky box its
//	shader's script names; leaf buffer elements (CREOcLeaf) are drawn with
//	the general program: the diffuse texture lit by the sun
//	and the object's ambient colour, or by its lightmap; vegetation by its
//	vertex colours; the terrain with texture coordinates from the world
//	position; the water by Water.cpp; the shadows by Shadows.cpp (in a
//	shadow map pass the items are the casters' depth). FOB_NEAREST objects (the first
//	person weapon) get a projection of their own and the depth range
//	0..0.1. The particle sprites of the scene are drawn in the blended
//	list after the water surfaces, the flares (Flares.cpp) after the rest
//	of the scene.
//
//////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include "Renderer.h"
#include "D3D12Device.h"
#include "D3D12Descriptors.h"
#include "Texture.h"
#include "PbrCompanion.h"
#include "Scene.h"
#include "Geometry.h"
#include "RayTracing.h"
#include "SkyFogBand.h"
#include "SpriteOrder.h"
#include "FogVolume.h"
#include "VegetationLight.h"

#include <bit>

namespace
{

constexpr float TERRAIN_SECTOR_SIZE = 64.0f;
//! r_Parallax's march (Shaders/Parallax.hlsli): its most steps (seen straight on a third of them), and the size of its depth
//! in pixels (seen straight on) below which it fades and at which it is gone (a pixel's shift is not seen: far off none).
constexpr uint32 PARALLAX_MOST_STEPS = 24;
constexpr float PARALLAX_FADE_FROM = 4, PARALLAX_FADE_TO = 1;
//! r_ParallaxFilter's most texels.
constexpr int PARALLAX_MOST_FILTER = 64;

bool HasNormal(int nFormat)
{
  switch (nFormat)
  {
  case VERTEX_FORMAT_P3F_N:
  case VERTEX_FORMAT_P3F_N_COL4UB:
  case VERTEX_FORMAT_P3F_N_TEX2F:
  case VERTEX_FORMAT_P3F_N_COL4UB_TEX2F:
  case VERTEX_FORMAT_P3F_N_COL4UB_COL4UB:
  case VERTEX_FORMAT_P3F_N_COL4UB_COL4UB_TEX2F:
    return true;
  default:
    return false;
  }
}

//! A shader of TemplDecalAdd or TemplDecalAdd_VLight (by its template's name; d3d12_DecalAddOpacity).
bool IsDecalAdd(const CShader *pSh)
{
  return pSh && std::string_view(pSh->GetTemplateName()).starts_with("templdecaladd");
}

bool HasColor(int nFormat)
{
  switch (nFormat)
  {
  case VERTEX_FORMAT_P3F_COL4UB:
  case VERTEX_FORMAT_P3F_COL4UB_TEX2F:
  case VERTEX_FORMAT_TRP3F_COL4UB_TEX2F:
  case VERTEX_FORMAT_P3F_COL4UB_COL4UB:
  case VERTEX_FORMAT_P3F_N_COL4UB:
  case VERTEX_FORMAT_P3F_N_COL4UB_TEX2F:
  case VERTEX_FORMAT_P3F_N_COL4UB_COL4UB:
  case VERTEX_FORMAT_P3F_COL4UB_COL4UB_TEX2F:
  case VERTEX_FORMAT_P3F_N_COL4UB_COL4UB_TEX2F:
  case VERTEX_FORMAT_P3F_COL4UB_TEX2F_TEX2F:
    return true;
  default:
    return false;
  }
}

void Set4(float v[4], float x, float y, float z, float w)
{
  v[0] = x; v[1] = y; v[2] = z; v[3] = w;
}

//! The alpha of an object fading in or out by its distance (SRenderItem::bFade): its colour's alpha a squared, as the
//! original's ambient pass takes it (its c0.w a^2, c6.w a: 0.706 for 0.840, 0.206 for 0.454 on Carrier's deck; the
//! vegetation's a^2 the same), above 0 (General.hlsl takes SDrawConstants::vEdgeFade.y above 0 as the draw's alpha
//! after the alpha test).
float FadeAlpha(const CCObject *pObj)
{
  const float a = std::clamp(pObj->m_Color.a, 0.0f, 1.0f);
  return std::max(a * a, 1e-6f);
}

float Det3(const Matrix44 &m)
{
  const float *d = m.data;
  return d[0] * (d[5] * d[10] - d[6] * d[9]) - d[1] * (d[4] * d[10] - d[6] * d[8]) + d[2] * (d[4] * d[9] - d[5] * d[8]);
}

//! The first person projection: near 0.01, far 40, m11 = 1 / tan(fov * ratio / 3).
Matrix44 MakeNearestProjection(const CCamera &cam)
{
  const float fRatio = cam.GetProjRatio() > 0 ? cam.GetProjRatio() : 0.75f;
  const float fNear = 0.01f, fFar = 40.0f;
  const float m11 = 1.0f / tanf(cam.GetFov() * fRatio / 3.0f);
  Matrix44 m;
  memset(m.data, 0, sizeof(m.data));
  m.data[0] = m11 * fRatio;
  m.data[5] = m11;
  m.data[10] = fFar / (fNear - fFar);
  m.data[11] = -1;
  m.data[14] = fNear * fFar / (fNear - fFar);
  return m;
}

//! The object's world matrix: the whole matrix with FOB_TRANS_* flags, else its translation only.
Matrix44 GetWorldMatrix(const CCObject *pObj)
{
  if (pObj->m_ObjFlags & FOB_TRANS_MASK)
    return pObj->m_Matrix;
  Matrix44 m;
  m.SetIdentity();
  m.data[12] = pObj->m_Matrix.data[12];
  m.data[13] = pObj->m_Matrix.data[13];
  m.data[14] = pObj->m_Matrix.data[14];
  return m;
}

//! The corner (x0, y0) of a terrain sector from its leaf buffer's box (or vertices).
void GetSectorCorner(CLeafBuffer *pLB, float &x0, float &y0)
{
  CLeafBuffer *pVC = pLB->GetVertexContainer();
  Vec3 vMin = pVC->m_vBoxMin;
  if (pVC->m_vBoxMin.x > pVC->m_vBoxMax.x && pVC->m_pSecVertBuffer && pVC->m_pSecVertBuffer->m_VS[VSF_GENERAL].m_VData)
  {
    const int nStride = CD3D12Pipeline::GetVertexSize(pVC->m_pSecVertBuffer->m_vertexformat);
    const byte *pData = (const byte *)pVC->m_pSecVertBuffer->m_VS[VSF_GENERAL].m_VData;
    vMin = Vec3(1e30f, 1e30f, 1e30f);
    for (int i = 0; i < pVC->m_SecVertCount && nStride > 0; i++)
    {
      const Vec3 &p = *(const Vec3 *)(pData + i * nStride);
      vMin.x = std::min(vMin.x, p.x);
      vMin.y = std::min(vMin.y, p.y);
    }
  }
  // The grid starts on a multiple of the sector size; half a metre of slack for rounding.
  x0 = floorf((vMin.x + 0.5f) / TERRAIN_SECTOR_SIZE) * TERRAIN_SECTOR_SIZE;
  y0 = floorf((vMin.y + 0.5f) / TERRAIN_SECTOR_SIZE) * TERRAIN_SECTOR_SIZE;
}

//! The box of the triangles of a leaf buffer's chunk (Geometry::GetTriangles, their vertices on the
//! CPU) in its object's space; false without them.
bool GetTrianglesBox(CLeafBuffer *pLB, const CMatInfo *pChunk, Vec3 &vMin, Vec3 &vMax)
{
  const std::span<const uint16> Inds = Geometry::GetTriangles(pLB, pChunk);
  const CLeafBuffer *pVC = pLB->GetVertexContainer();
  if (Inds.empty() || !pVC->m_pSecVertBuffer || !pVC->m_pSecVertBuffer->m_VS[VSF_GENERAL].m_VData)
    return false;
  const int nStride = CD3D12Pipeline::GetVertexSize(pVC->m_pSecVertBuffer->m_vertexformat);
  const byte *pData = (const byte *)pVC->m_pSecVertBuffer->m_VS[VSF_GENERAL].m_VData;
  if (nStride <= 0)
    return false;
  vMin = Vec3(1e30f, 1e30f, 1e30f);
  vMax = Vec3(-1e30f, -1e30f, -1e30f);
  for (const uint16 i : Inds)
  {
    if (i >= pVC->m_SecVertCount)
      return false;
    const Vec3 &p = *(const Vec3 *)(pData + (size_t)i * nStride);
    vMin.CheckMin(p);
    vMax.CheckMax(p);
  }
  return true;
}

uint8 CullOf(ECull eCull, bool bMirrored)
{
  switch (eCull)
  {
  case eCULL_None:
    return R_CULL_NONE;
  case eCULL_Front:
    return bMirrored ? R_CULL_BACK : R_CULL_FRONT;
  default:
    return bMirrored ? R_CULL_FRONT : R_CULL_BACK;
  }
}

//! The sphere an object's point lights attenuate over: the centre of the leaf buffer's box plus the
//! object's position, half the box diagonal.
void GetLightSphere(const Matrix44 &World, CLeafBuffer *pLB, Vec3 &vCenter, float &r)
{
  vCenter = Vec3(World.data[12], World.data[13], World.data[14]);
  r = 0;
  const CLeafBuffer *pVC = pLB->GetVertexContainer();
  if (pVC->m_vBoxMin.x <= pVC->m_vBoxMax.x)
  {
    vCenter += (pVC->m_vBoxMin + pVC->m_vBoxMax) * 0.5f;
    r = (pVC->m_vBoxMax - pVC->m_vBoxMin).GetLength() * 0.5f;
  }
}

//! Light n of the draw: the point light pLight on the object, lit per vertex with the attenuation
//! 1 / (a0 + a1 d) up to its range. Characters get (0.01, 5.07756 / R) up to 50.416 R. Static
//! objects get a line through the falloff f(x) = 2 (1 - 3 v^2 + 2 v^3), v = min(x / (0.9 R), 1),
//! at the nearest and the farthest point of the object's sphere (GetLightSphere), up to where it
//! reaches 1/256. Bump mapped draws light per pixel, falling off linearly to the radius; the others
//! per pixel with d3d12_PixelLighting take these values (DF2_VERTEX_LIGHTS), static objects the
//! falloff f itself (DF2_SMOOTH_FALLOFF). fRayGap: the least gap short of the light its rays end
//! (XR_RAY_LIGHT; a projector's d3d12_RTProjectorShadowGap).
void SetPointLight(SDrawConstants &dc, uint32 n, const CDLight *pLight, const CCObject *pObj, const Vec3 &vCenter, float r,
                   float fRayGap = 0)
{
  const float R = std::max(pLight->m_fRadius, 0.01f);
  float a0, a1, fRange;
  if (pObj->m_pCharInstance)
  {
    a0 = 0.01f;
    a1 = 5.07756f / R;
    fRange = 50.416f * R;
  }
  else
  {
    auto Falloff = [R](float x)
    {
      const float v = std::min(x / (0.9f * R), 1.0f);
      return 2 * (1 - 3 * v * v + 2 * v * v * v);
    };
    const float d = std::max((pLight->m_Origin - vCenter).GetLength(), 0.1f);
    const float x1 = std::max(d - r, 0.1f * R);
    const float x2 = std::min(std::max(d + r, 0.1f * R), 0.99f * R);
    const float g1 = 1 / std::max(Falloff(x1), 0.1f), g2 = 1 / std::max(Falloff(x2), 0.1f);
    float s = x2 > x1 ? (g2 - g1) / (x2 - x1) : 0.0f;
    a0 = g1 - s * x1;
    if (a0 < 0.01f)
    {
      a0 = 0.01f;
      s = (g1 - 0.01f) / x1;
    }
    a1 = std::max(s, 0.0f);
    fRange = a0 > 256 ? 0.0f : (256 - a0) / std::max(a1, 0.01f);
  }
  Set4(dc.vLightColor[n], pLight->m_Color.r, pLight->m_Color.g, pLight->m_Color.b, std::max(fRayGap, 0.0f));
  Set4(dc.vLightSpec[n], pLight->m_SpecColor.r, pLight->m_SpecColor.g, pLight->m_SpecColor.b, 1);
  Set4(dc.vLightPos[n], pLight->m_Origin.x, pLight->m_Origin.y, pLight->m_Origin.z, 1);
  Set4(dc.vLightAtten[n], a0, a1, fRange, 1 / R);
}

}

void CD3D12Renderer::BeginScene3D()
{
  if (!m_pScene || !EnsureFrame())
    return;
  // The sun of the scene as the directional light (black without one); each object can also get
  // lights of its own (SetObjectLights).
  Vec3 vDir(0, 0, 1);
  CFColor Color(0, 0, 0, 1), Spec(0, 0, 0, 1);
  if (const CDLight *pSun = m_pScene->GetSun())
  {
    vDir = m_pScene->GetSunDirection();
    Color = m_pScene->GetSunColor();
    Spec = pSun->m_SpecColor;
  }
  vDir.Normalize();
  m_SunDir[0] = vDir.x; m_SunDir[1] = vDir.y; m_SunDir[2] = vDir.z;
  m_SunColor[0] = Color.r; m_SunColor[1] = Color.g; m_SunColor[2] = Color.b;
  m_SunSpec[0] = Spec.r; m_SunSpec[1] = Spec.g; m_SunSpec[2] = Spec.b;
  if (m_pFrameDump)
  {
    fprintf(m_pFrameDump.get(), "sun: direction (%.3f %.3f %.3f) colour (%.2f %.2f %.2f) specular (%.2f %.2f %.2f)\n", vDir.x, vDir.y, vDir.z,
            Color.r, Color.g, Color.b, Spec.r, Spec.g, Spec.b);
    fprintf(m_pFrameDump.get(), "fog: %s, %g to %g, colour (%.3f %.3f %.3f)\n", m_bFog ? "on" : "off", m_fFogStart, m_fFogEnd, m_FogColor[0],
            m_FogColor[1], m_FogColor[2]);
    // The scene's lights, by the bit of m_DynLMMask that names each.
    const std::span<CDLight *const> Lights = m_pScene->GetLights();
    for (size_t i = 0; i < Lights.size(); i++)
    {
      if (const CDLight *p = Lights[i])
      {
        fprintf(m_pFrameDump.get(), "light %zu: origin (%.1f %.1f %.1f) colour (%.2f %.2f %.2f) radius %.1f flags 0x%x", i, p->m_Origin.x,
                p->m_Origin.y, p->m_Origin.z, p->m_Color.r, p->m_Color.g, p->m_Color.b, p->m_fRadius, p->m_Flags);
        // A projector's image: its name, flags2 (FT2_CUBEASSINGLETEXTURE: one picture made a cube, FT2_REPLICATETOALLSIDES,
        // FT2_CHECKFORALLSEQUENCES), its frames, the frustum and the frame time.
        if (const CTexture *pImage = static_cast<const CTexture *>(p->m_pLightImage))
          fprintf(m_pFrameDump.get(), " image '%s' flags2 0x%x frames %zu frustum %.1f angles (%.1f %.1f %.1f) anim speed %g",
                  pImage->m_Name.c_str(), pImage->m_nFlags2, pImage->m_Sequence.size() + 1, p->m_fLightFrustumAngle, p->m_ProjAngles.x,
                  p->m_ProjAngles.y, p->m_ProjAngles.z, p->m_fAnimSpeed);
        fprintf(m_pFrameDump.get(), "\n");
      }
    }
  }
  m_NearestProj = MakeNearestProjection(m_Camera);
  m_nSceneSkyBox = -1;
  m_fSceneSkyTurn[0] = 1;
  m_fSceneSkyTurn[1] = 0;
  InvalidateFrameConstants();

  // The main view of the game clears colour and depth before its scene (with an upscaler, its
  // scene targets; with r_HDRRendering, the HDR target).
  if ((m_nSceneFlags & SHDF_ALLOWHDR) && m_nRecurseLevel <= 1)
  {
    BeginMainScene();
    const float Clear[4] = { m_vClearColor.x, m_vClearColor.y, m_vClearColor.z, 0 };
    m_pDevice->ClearColor(Clear);
    m_pDevice->ClearDepth(1.0f, 0, true, true);
  }
}

void CD3D12Renderer::DrawItems(SRenderItem *pItems, int nItems, int eList)
{
  // The engine's frame profiler, a counter per list.
  static CFrameProfiler s_Profilers[eRL_Num] = {
    { iSystem, "CD3D12Renderer::DrawItems:Opaque", PROFILE_RENDERER },
    { iSystem, "CD3D12Renderer::DrawItems:Nearest", PROFILE_RENDERER },
    { iSystem, "CD3D12Renderer::DrawItems:Blended", PROFILE_RENDERER },
  };
  CFrameProfilerSection ProfilerSection(eList >= 0 && eList < eRL_Num ? &s_Profilers[eList] : nullptr);
  if (!m_pScene || !EnsureFrame())
    return;
  // The particle sprites among the blended objects.
  SpriteOrder::SRun Sprites;
  if (eList == eRL_Blended)
    SortSprites(Sprites);
  const int nSprites = (int)Sprites.Order.size();
  const auto DrawSpritesTo = [&](int nEnd)
  {
    if (Sprites.nNext >= nEnd)
      return;
    KeepSceneForReactive();
    GpuSection("blended");
    m_fDrawHeat = 0;
    DrawSprites(Sprites, nEnd);
  };
  // The flares after the rest of the scene, before the elements over it.
  bool bFlares = eList != eRL_Blended;
  // Under the ocean's surface (d3d12_WaterUnder; or its near plane, d3d12_WaterUnderLine) the light in its water over the
  // scene after the last water surface, the sprites after it.
  bool bUnder = eList != eRL_Blended || !UnderPassOn();
  const bool bUnderDrawn = m_bUnderDrawn;  // (a list drawn inside a draw: a mirror's)
  m_bUnderDrawn = false;
  int nLastWater = -1;
  for (int i = 0; i < nItems && !bUnder; i++)
    if (pItems[i].pRE && (pItems[i].eDrawClass == eDC_Water || pItems[i].eDrawClass == eDC_WaterBeach))
      nLastWater = i;
  // A list copies the scene as drawn before it (the water, the flares, the glass of a scope).
  m_bSceneCopied = false;
  m_bSceneCopyOld = false;
  m_WaterRects.clear();
  EBlendStage eStage = eBS_Past;
  const auto EnterStage = [&](EBlendStage eNext)
  {
    if (eNext == eStage)
      return;
    if (eStage == eBS_Past)
      DrawSpritesTo(Sprites.nPast);
    if (eNext == eBS_Water)
      m_bSceneCopied = false;  // the water's copy has everything past its surface
    if (eStage == eBS_Water)
      m_bSceneCopyOld = m_bSceneCopied;
    if (eNext == eBS_OverScene)
      DrawSpritesTo(nSprites);
    eStage = eNext;
  };
  // d3d12_UnderwaterBodies: in the main view's opaque list with the camera above the ocean, the characters under its level
  // (the fish; UnderwaterBody.h) after the rest of it without writing the depth, so that the water over them takes the
  // floor under them (its shore's foam took a fish just under the surface for a shallow floor: white foam in its shape).
  float fBodyLevel = 0, fBodyCameraZ = 0;
  bool bBodies = false;
  if (CV_d3d12_UnderwaterBodies > 0 && eList == eRL_Opaque && (m_nSceneFlags & SHDF_ALLOWHDR) && m_nRecurseLevel <= 1 && !m_bReflectionPass &&
      !m_bSpritePass && !m_bShadowMapPass && !m_bEnvCubePass && !m_bCascadePass && !m_bRayCaptureWalk && !WantsPathTracing())
  {
    I3DEngine *p3DEngine = iSystem ? iSystem->GetI3DEngine() : nullptr;
    fBodyLevel = p3DEngine ? p3DEngine->GetWaterLevel() : 0;
    fBodyCameraZ = m_Camera.GetPos().z;
    bBodies = p3DEngine && fBodyCameraZ > fBodyLevel;
  }
  std::vector<int> Bodies;
  // d3d12_DepthPrepass: the main view's opaque surfaces that write the depth and discard nothing
  // into the depth buffer first, without a pixel shader (DrawGeometry); the list then shades only
  // the pixels it keeps, where at 4K it shaded each pixel 4 to 6 times outdoors. Its depth test
  // is unchanged: whatever the order, a pixel ends with the nearest of the surfaces, and the same
  // vertex shader, matrix and vertex streams give each surface the same depth in both (as the
  // light passes' DEPTHFUNC_EQUAL needs), so the frames are the same.
  if (CV_d3d12_DepthPrepass && eList == eRL_Opaque && (m_nSceneFlags & SHDF_ALLOWHDR) && m_nRecurseLevel <= 1 && !m_bReflectionPass &&
      !m_bSpritePass && !m_bShadowMapPass && !m_bEnvCubePass && !m_bCascadePass)
  {
    GpuSection("depth prepass");
    const float fDepthMin = m_fDepthMin, fDepthMax = m_fDepthMax;
    const bool bItemScissor = m_bItemScissor;
    const RECT ItemScissor = m_ItemScissor;
    m_bDepthPrepass = true;
    for (int i = 0; i < nItems; i++)
    {
      const SRenderItem &it = pItems[i];
      if (it.pRE && it.pRE->m_Type == eDATA_OcLeaf &&
          (it.eDrawClass == eDC_Opaque || it.eDrawClass == eDC_VColor || it.eDrawClass == eDC_Terrain || it.eDrawClass == eDC_WaterBottom) &&
          !(bBodies && LooksPastUnderwater(it, fBodyLevel, fBodyCameraZ)))
        DrawLeafItem(it);
    }
    m_bDepthPrepass = false;
    m_fDepthMin = fDepthMin;
    m_fDepthMax = fDepthMax;
    m_bItemScissor = bItemScissor;
    m_ItemScissor = ItemScissor;
    // The sun's shadow by rays at the surfaces in the depth buffer, for the list's receivers.
    DrawRaySunMask();
  }
  GpuSection(eList == eRL_Opaque ? "opaque" : eList == eRL_Nearest ? "nearest" : "water");
  if (m_pFrameDump)
    fprintf(m_pFrameDump.get(), "list %d: %d items, recursion %d, scene flags 0x%x\n", eList, nItems, m_nRecurseLevel, m_nSceneFlags);
  // Heat vision colours the main view's scene (DrawGeometry adds DF2_HEAT).
  m_bHeatPass = m_bHeatVision && (m_nSceneFlags & SHDF_ALLOWHDR) && m_nRecurseLevel <= 1 && !m_bReflectionPass && !m_bSpritePass &&
                !m_bShadowMapPass;
  const int nCoverAt = eList == eRL_Blended ? VolumetricCoverAt({ pItems, (size_t)nItems }) : -1;
  for (int i = 0; i < nItems; i++)
  {
    const SRenderItem &it = pItems[i];
    if (!it.pRE)
      continue;
    if (bBodies && LooksPastUnderwater(it, fBodyLevel, fBodyCameraZ))
    {
      Bodies.push_back(i);
      continue;
    }
    if (!bUnder && i > nLastWater)
    {
      DrawUnderwater();
      bUnder = true;
    }
    if (eList == eRL_Blended)
    {
      EnterStage(BlendStage(it));
      // The farther sprites before an object, never between its passes (its light and fog lie over its first one).
      const int nEnd = eStage == eBS_Past ? Sprites.nPast : nSprites;
      if (Sprites.nNext < nEnd && (eStage == eBS_Past || eStage == eBS_FarToNear) &&
          (i == 0 || pItems[i - 1].pRE != it.pRE || pItems[i - 1].pObj != it.pObj))
        DrawSpritesTo(CV_d3d12_SpriteSort > 1 ? SpriteOrder::FartherEnd(Sprites.Dist2, Sprites.Order, Sprites.nNext, nEnd, BlendDistance(it))
                                              : nEnd);
    }
    if (!bFlares && ScreenElementRank(it.pRE) > 0)
    {
      DrawFlares({ pItems, (size_t)nItems });
      bFlares = true;
    }
    // A water surface is the water's time wherever the sort puts it (an alpha tested plant may come
    // first), the rest of the list the blended list's (also after the flares).
    if (eList == eRL_Blended)
      GpuSection(it.eDrawClass == eDC_Water || it.eDrawClass == eDC_WaterBeach ? "water" : "blended");
    if (m_pFrameDump)
      DumpItem(i, it, eList);
    if (i == nCoverAt)
      CopyVolumetricCover();
    m_fDrawHeat = m_bHeatPass ? ItemHeat(it) : 0;
    switch (it.pRE->m_Type)
    {
    case eDATA_OcLeaf:
      DrawLeafItem(it);
      break;
    case eDATA_Sky:
      DrawSkyItem(it);
      break;
    case eDATA_FarTreeSprites:
    case eDATA_TerrainDetailTextureLayers:
    case eDATA_TerrainParticles:
      // They draw themselves through the 3D engine (immediate calls of the renderer).
      it.pRE->mfDraw(RE_ShaderArg(it.pShader), nullptr);
      break;
    default:
      break;
    }
  }
  if (!Bodies.empty())
  {
    m_bNoDepthWrite = true;
    for (int i : Bodies)
    {
      if (m_pFrameDump)
      {
        DumpItem(i, pItems[i], eList);
        fprintf(m_pFrameDump.get(), "    under the ocean (d3d12_UnderwaterBodies): drawn last, without the depth\n");
      }
      m_fDrawHeat = m_bHeatPass ? ItemHeat(pItems[i]) : 0;
      DrawLeafItem(pItems[i]);
    }
    m_bNoDepthWrite = false;
  }
  if (!bUnder)
    DrawUnderwater();
  EnterStage(eBS_OverScene);
  if (!bFlares)
    DrawFlares({ pItems, (size_t)nItems });
  m_bUnderDrawn = bUnderDrawn;
  m_bHeatPass = false;
  m_fDrawHeat = 0;
  m_bItemScissor = false;
  m_fDepthMin = 0;
  m_fDepthMax = 1;
  if (eList == eRL_Opaque)
    EndRaySunMask();
}

float CD3D12Renderer::ItemHeat(const SRenderItem &it) const
{
  // Characters come with FOB_HOTAMBIENT (m_fHeatFactor 1); the object a character carries has a
  // heat source (DLF_HEATSOURCE) of its own in its light mask.
  const CCObject *pObj = it.pObj;
  if (!pObj)
    return 0;
  float fHeat = 0;
  if (pObj->m_ObjFlags & FOB_HOTAMBIENT)
    fHeat = pObj->m_fHeatFactor > 0 ? std::min(pObj->m_fHeatFactor, 1.0f) : 1.0f;
  const std::span<CDLight *const> Lights = m_pScene->GetLights();
  for (size_t i = 0; i < Lights.size() && i < 32; i++)
  {
    if (Lights[i] && (Lights[i]->m_Flags & DLF_HEATSOURCE) && (pObj->m_DynLMMask & (1u << i)))
      fHeat = std::max(fHeat, 0.7f);
  }
  return fHeat;
}

float CD3D12Renderer::ParallaxDepthOf(const CTexture &Diffuse) const
{
  if (!CV_r_Parallax || !(CV_r_ParallaxDepth > 0))
    return 0;
  return CV_r_ParallaxDepth * (CV_r_ParallaxMaterials ? Diffuse.m_fParallaxShare : 1.0f);
}

float CD3D12Renderer::PbrMeanRoughness(const CTexture &Diffuse)
{
  if (Diffuse.m_pPbrR && Diffuse.m_pPbrR->IsTextureLoaded())
    return Diffuse.m_pPbrR->m_vPbrMean[0];
  return Diffuse.m_pPbrM ? Diffuse.m_pPbrM->m_vPbrMean[0] : 1.0f;
}

bool CD3D12Renderer::PbrReflects(const CTexture &Diffuse) const
{
  return CV_d3d12_RTPbrReflections > 0 && WantsRaySurfaces() && Diffuse.m_pPbrM && Diffuse.m_pPbrM->IsTextureLoaded() &&
         PbrMeanRoughness(Diffuse) <= (Diffuse.m_pPbrM->m_vPbrMean[1] >= PBR_REFLECT_METAL ? PBR_REFLECT_METAL_ROUGH : PBR_REFLECT_ROUGH);
}

bool CD3D12Renderer::GetPlantWind(const CCObject *pObj, Wind::SWind &w)
{
  // The picture of a far plant is taken once.
  if (CV_r_VegetationBending <= 0 || m_bSpritePass)
    return false;
  if (m_pScene->GetWind(pObj, w))
    return true;
  // The engine's casters among the live ones have no waves: as the plant that stands there.
  if (m_CascadeWinds.empty() || !m_bCascadePass || m_nCascadeSet != 1)
    return false;
  const auto it = m_CascadeWinds.find(PlaceKey(pObj->GetTranslation()));
  if (it == m_CascadeWinds.end())
    return false;
  w = it->second;
  return true;
}

void CD3D12Renderer::DrawLeafItem(const SRenderItem &it)
{
  // A light mapped surface's copy for a light its light map has (CScene::BuildLists).
  if (it.bBakedLightCopy)
    return;
  CREOcLeaf *pLeaf = static_cast<CREOcLeaf *>(it.pRE);
  CLeafBuffer *pLB = pLeaf->m_pBuffer;
  if (!pLB)
    return;
  std::optional<SGeomDraw> Geom = Geometry::GetDraw(pLB, pLeaf->m_pChunk);
  if (!Geom)
    return;
  const CCObject *pObj = it.pObj;
  const CShader *pSh = it.pShader;
  const SRenderShaderResources *pRes = it.pRes;
  const EDrawClass eDC = it.eDrawClass;
  if (eDC == eDC_NoDraw || eDC == eDC_Engine || eDC == eDC_Sky || (eDC == eDC_ShadowOnly && !m_bShadowMapPass))
    return;
  // The planes of TemplMuzzleFlash_Auto stand for shafts of sunlight (Training's bunker): none while the volumetric light
  // has them by rays (d3d12_VolumetricLightRays).
  if (pSh->GetProps().bEdgeFade && HasVolumetricShafts())
  {
    if (m_pFrameDump && !m_bRayCaptureWalk)
      fprintf(m_pFrameDump.get(), "shafts of sunlight's plane ('%s') not drawn: the volumetric light's sun by rays has them\n", pSh->GetTemplateName());
    return;
  }
  // The objects that show the scene around them are not in its environment cubes.
  if (m_bEnvCubePass && pSh->GetProps().UsesAutoCube())
    return;
  // The fog volume pass: the element once more, with the ID of the fog volume it is in, in the
  // sort group eS_FogShader (the object of a static one has FOB_FOGPASS), and the volume's cap
  // ("foglayer"); drawn with r_VolumetricFog. The fog of the ocean's volume over what is under it
  // is the water's (Water.cpp) while the camera is above the water, but for the caustics of its
  // sectors; under the water it is the volume's own, as in the other volumes.
  const bool bFogPass = eDC == eDC_FogLayer || it.bFogPass ||
                        (eDC != eDC_Caustics && ((it.nSort & ~EFSLIST_MASK) == eS_FogShader || (pObj->m_ObjFlags & FOB_FOGPASS)));
  // The depth prepass and the scene for rays: the first pass alone, which writes the depth.
  if ((m_bDepthPrepass || m_bRayCaptureWalk) && (bFogPass || (pObj->m_ObjFlags & FOB_LIGHTPASS)))
    return;
  // Under the ocean with d3d12_WaterUnder the light in its water is DrawUnderwater's over all that the blended list's water
  // surfaces leave, the blended objects after them taking it over their own colour (SetUnderwaterFog).
  const SFogVolume *pFogVolume = bFogPass ? m_pScene->GetFogVolume(it.nFog) : nullptr;
  if (bFogPass && (!pFogVolume || (pFogVolume->bCaustics && (m_bReflectionPass || m_Camera.GetPos().z >= pFogVolume->fFogLayerZ)) ||
                   (pFogVolume->bCaustics && UnderwaterOn()) ||
                   !IsVolumetricFogOn() || m_bShadowMapPass || m_bSpritePass))
    return;

  // Transform, depth range and scissor.
  const Matrix44 World = GetWorldMatrix(pObj);
  const bool bNearest = (pObj->m_ObjFlags & FOB_NEAREST) != 0;
  const Matrix44 WorldViewProj = World * m_CameraView * (bNearest ? m_NearestProj : m_ProjMatrix);
  m_fDepthMin = 0;
  m_fDepthMax = bNearest ? 0.1f : 1.0f;
  m_bItemScissor = pObj->m_nScissorX2 > pObj->m_nScissorX1 && pObj->m_nScissorY2 > pObj->m_nScissorY1;
  m_ItemScissor = { pObj->m_nScissorX1, pObj->m_nScissorY1, pObj->m_nScissorX2, pObj->m_nScissorY2 };
  // A procedural flare: a glow built around the chunk (Flares.cpp), casting no shadow.
  if (eDC == eDC_ProcFlare)
  {
    if (!m_bShadowMapPass && !m_bSpritePass && !m_bRayCaptureWalk)
      DrawProcFlare(it, World);
    return;
  }

  SPipelineKey Key = {};
  Key.nState = GS_DEPTHWRITE;
  Key.nProgram = eD3D12P_General;
  Key.nVertexFormat = (uint8)Geom->nVertexFormat;
  // A face of an environment cube is mirrored (EnvCubes.cpp).
  Key.nCull = CullOf(GetCullMode(pSh, pRes), (Det3(World) < 0) != m_bEnvCubePass);
  // The water reflection sees the land from below the water: both sides, so that where the waves move
  // the reflection over a shore, it shows the land rather than the sky behind it, and an object
  // standing in the water, cut open by the water plane, shows its inside rather than a hole.
  if (m_bReflectionPass && !m_bMirrorPass)
    Key.nCull = R_CULL_NONE;
  Key.bWireframe = m_nPolygonMode == R_WIREFRAME_MODE ? 1 : 0;
  Key.bDepthBias = (it.nSort & ~EFSLIST_MASK) == eS_Decal ? 1 : 0;

  SDrawConstants dc = DefaultDrawConstants();
  memcpy(dc.mWorld, World.data, sizeof(dc.mWorld));
  memcpy(dc.mWorldViewProj, WorldViewProj.data, sizeof(dc.mWorldViewProj));
  if (Wind::SWind PlantWind; GetPlantWind(pObj, PlantWind))
  {
    Wind::Pack(dc.mWorld, PlantWind);
    if (m_pFrameDump)
      fprintf(m_pFrameDump.get(), "bent by the wind: waves (%.3f, %.3f), before (%.3f, %.3f), by the height %.4f\n", PlantWind.vNow[0], PlantWind.vNow[1],
              PlantWind.vBefore[0], PlantWind.vBefore[1], PlantWind.fBending);
    if (const CLeafBuffer *pVC = pLB->GetVertexContainer(); pVC && m_pRayScene)
      Wind::Shear(PlantWind, pVC->m_vBoxMax.z, m_pRayScene->m_vCaptureShear);
  }
  std::optional<D3D12_VERTEX_BUFFER_VIEW> PrevPos;
  if (!m_bDepthPrepass && !m_bRayCaptureWalk)
  {
    SetObjectMotion(dc, pObj, World, bNearest);
    if (pObj->m_pCharInstance && !bNearest && m_bUpscaling && m_pDevice->IsSceneBound())
    {
      PrevPos = Geometry::GetPrevPositions(pLB, *Geom, pObj->m_pCharInstance);
      if (m_pFrameDump)
        fprintf(m_pFrameDump.get(), "    motion from %s\n", PrevPos->BufferLocation != Geom->VB.BufferLocation ? "the pose a frame ago" : "the pose now");
    }
  }

  // The diffuse texture; without one the texture the leaf buffer was given (terrain, grass).
  CTexture *pTex = GetDiffuseTexture(pRes);
  if (!pTex && m_pTextures)
    pTex = m_pTextures->GetByID(pLB->m_nClientTextureBindID);
  if (pTex && !pTex->IsCube())
  {
    dc.nFlags |= DF_TEX0;
    dc.nTex0 = pTex->GetSRV();
    dc.nSamplers = pTex->GetSampler();
  }
  CTexture *const pDiffuse = (dc.nFlags & DF_TEX0) ? pTex : nullptr;
  // The cube map templates: the environment cube map in place of the texture, which is added
  // unlit: whole (TemplReflCMDecal), signed (- 0.5, TemplReflCMDecalAddSig), a tenth of it
  // (TemplGlassCM, 0.098 for TemplGlassCM_FP). The glass sees the cube through itself (the view
  // vector refracted with the ratio 1.05) and reflected, mixed by F = saturate(0.2 + 2 *
  // (1 - N.V)^2); not lit. TemplReflCMDecal_ReflAmountOpacity: the texture plus the cube times
  // the gloss map (the reflect amount; the whole cube without one), lit together. The auto cube
  // map is the cube of the scene around the object (EnvCubes.cpp; also of the other *EnvCM
  // templates); before it has one, the material's cube. The templates of the original's vertex and
  // pixel shaders (DF2_CUBE_SHADER, General.hlsl) with the material's public parameters, the
  // script's values without them: TemplRefrCM the cube seen through (the view vector refracted by
  // "Refraction") times 1 - k plus the texture times k ("DiffuseAmount"); the dispersion seen
  // through with the ratios 1.10 / 1.08 / 1.06 for red, green and blue and reflected by the glass's
  // fresnel term; TemplGlassCM_PS20 seen through and reflected by the angle's sine, its texture a
  // rainbow at the cosine; the bump refraction through the normal map, the bump glass adding the
  // cube reflected about the bumped normal ("RefractAmount" and "ReflectAmount", or by the fresnel
  // term), times the vertex colours; TemplReflCMDecal_ReflAmountAlpha the texture plus the cube
  // times its alpha, TemplReflCMDecalMod the cube times the texture, lit.
  const SShaderProps &Props = pSh->GetProps();
  if (Props.eEnvMap != EEnvMap::None)
  {
    const int nAutoCube = Props.UsesAutoCube() ? GetEnvCubeSRV(it) : -1;
    if (CTexture *pCube = nAutoCube < 0 ? GetEnvCubeMap(it.pRes) : nullptr; pCube || nAutoCube >= 0)
    {
      CTexture *pWhite = m_pTextures ? m_pTextures->GetWhite() : nullptr;
      const bool bTex = (dc.nFlags & DF_TEX0) != 0;
      // The texture as tex4, white without one.
      const uint32 nDecal = bTex || !pWhite ? dc.nTex0 : pWhite->GetSRV();
      auto CubeShader = [&](float fMode)
      {
        dc.nFlags2 |= DF2_CUBE_SHADER;
        dc.vParams3[3] = fMode;
      };
      switch (Props.eEnvMap)
      {
      case EEnvMap::CubeDecalAlpha:
      case EEnvMap::CubeModulate:
        dc.nTex4 = nDecal;
        CubeShader(Props.eEnvMap == EEnvMap::CubeDecalAlpha ? 5.0f : 6.0f);
        break;
      case EEnvMap::Refract:
      {
        const float k = GetResourceFloat(it.pRes, "DiffuseAmount", 0.1f);
        if (bTex)
        {
          dc.nFlags2 |= DF2_ADD_TEX4;
          dc.nTex4 = dc.nTex0;
          Set4(dc.vAddColor, k, k, k, 0);
        }
        Set4(dc.vParams2, 1 - k, 0, 0, GetResourceFloat(it.pRes, "Refraction", 1.05f));
        CubeShader(1);
        break;
      }
      case EEnvMap::Dispersion:
        Set4(dc.vParams2, 2, 2, 0.2f, 0);
        Set4(dc.vParams3, 1.10f, 1.08f, 1.06f, 0);
        CubeShader(2);
        break;
      case EEnvMap::GlassPS20:
      {
        static const float vBase[3] = { 0.72f, 0.7f, 0.76f };
        float vColor[3];
        GetResourceColor(it.pRes, "BaseColor", vBase, vColor);
        dc.nTex4 = nDecal;
        Set4(dc.vParams0, vColor[0], vColor[1], vColor[2], 0);
        Set4(dc.vParams2, GetResourceFloat(it.pRes, "RefractionScale", 1), GetResourceFloat(it.pRes, "ReflectionScale", 1),
             GetResourceFloat(it.pRes, "RainbowScale", 0.2f), GetResourceFloat(it.pRes, "IndexOfRefractionRatio", 1.14f));
        Set4(dc.vParams3, GetResourceFloat(it.pRes, "RainbowSpread", 0.18f), GetResourceFloat(it.pRes, "Ambient", 0.2f), 0, 0);
        CubeShader(3);
        break;
      }
      case EEnvMap::BumpRefract:
      case EEnvMap::BumpGlass:
      case EEnvMap::BumpGlassFresnel:
      {
        // vParams2: the refraction's bump scale, ratio and amount, the reflection's amount; vParams0: x
        // the reflection's bump scale, y 1 for the amounts by the fresnel term (vParams3.xyz), z 1 with
        // a normal map (tex3).
        const bool bRefract = Props.eEnvMap == EEnvMap::BumpRefract, bFresnel = Props.eEnvMap == EEnvMap::BumpGlassFresnel;
        CTexture *pBump = GetNormalMap(it.pRes);
        if (pBump)
          dc.nTex3 = pBump->GetSRV();
        Set4(dc.vParams2, GetResourceFloat(it.pRes, bRefract ? "BumpScale" : "RefractBumpScale", bRefract ? 0.3f : 0.5f),
             GetResourceFloat(it.pRes, "Refraction", bRefract ? 1.5f : 1.2f), bRefract ? 1.0f : GetResourceFloat(it.pRes, "RefractAmount", 0.7f),
             bRefract ? 0.0f : GetResourceFloat(it.pRes, "ReflectAmount", 0.3f));
        Set4(dc.vParams0, GetResourceFloat(it.pRes, "ReflectBumpScale", bFresnel ? 0.1f : 0.5f), bFresnel ? 1.0f : 0.0f, pBump ? 1.0f : 0.0f, 0);
        Set4(dc.vParams3, 2, 2, 0.2f, 0);
        CubeShader(4);
        break;
      }
      case EEnvMap::CubeDecalAmount:
      {
        CTexture *pAmount = GetGlowMap(it.pRes);
        dc.nTex4 = nDecal;
        dc.nTex5 = pAmount ? pAmount->GetSRV() : pWhite ? pWhite->GetSRV() : dc.nTex4;
        dc.nFlags2 |= DF2_REFL_AMOUNT;
        Set4(dc.vAddColor, bTex ? 1.0f : 0.0f, bTex ? 1.0f : 0.0f, bTex ? 1.0f : 0.0f, 0);
        break;
      }
      default:
        break;
      }
      if ((Props.eEnvMap == EEnvMap::CubeDecal || Props.eEnvMap == EEnvMap::CubeAddSigned || Props.eEnvMap == EEnvMap::Glass ||
           Props.eEnvMap == EEnvMap::GlassFixed) && bTex)
      {
        const float k = Props.eEnvMap == EEnvMap::Glass ? 0.1f : Props.eEnvMap == EEnvMap::GlassFixed ? 25.0f / 255.0f : 1.0f;
        dc.nFlags2 |= DF2_ADD_TEX4;
        dc.nTex4 = dc.nTex0;
        Set4(dc.vAddColor, k, k, k, Props.eEnvMap == EEnvMap::CubeAddSigned ? -0.5f : 0.0f);
      }
      if (Props.eEnvMap == EEnvMap::Glass)
      {
        dc.nFlags2 |= DF2_GLASS;
        Set4(dc.vParams2, 2, 2, 0.2f, 1.05f);
      }
      dc.nFlags = (dc.nFlags & ~DF_TEX0) | DF_CUBE0;
      dc.nTex0 = pCube ? pCube->GetSRV() : nAutoCube;
      dc.nSamplers = XR_SAMPLER_LINEAR_CLAMP;
      pTex = pCube;
    }
  }
  // The *_EnvCMAmb templates: a quarter of the ambient light of their first pass is the material's
  // cube (the default cube without one) reflected about the vertex normal, unlit.
  if (Props.bAmbientCube && !(pObj->m_ObjFlags & FOB_LIGHTPASS))
  {
    if (CTexture *pAmbientCube = GetEnvCubeMap(it.pRes))
    {
      dc.nFlags2 |= DF2_AMBIENT_CUBE;
      dc.nTex6 = pAmbientCube->GetSRV();
    }
  }
  float vRow0[3], vRow1[3];
  GetTexTransform(pSh, pRes, EFTT_DIFFUSE, vRow0, vRow1);
  if (vRow0[0] != 1 || vRow0[1] != 0 || vRow0[2] != 0 || vRow1[0] != 0 || vRow1[1] != 1 || vRow1[2] != 0)
  {
    dc.nFlags |= DF_TEXMATRIX;
    Set4(dc.vTexMat0, vRow0[0], vRow0[1], vRow0[2], 0);
    Set4(dc.vTexMat1, vRow1[0], vRow1[1], vRow1[2], 0);
  }
  // The fixed function templates' second layer (the gloss or the opacity map), moving on its own:
  // tex4 at uv0 + (vTexMat0.w, vTexMat1.w), its motion less the texture's.
  if (Props.eLayer2 != ELayer2::None && (dc.nFlags & DF_TEX0) && !(dc.nFlags2 & DF2_ADD_TEX4))
  {
    CTexture *pLayer = Props.eLayer2 == ELayer2::BlendOpacity ? m_pShaders->LoadResourceTexture(it.pRes, EFTT_OPACITY) : GetGlowMap(it.pRes);
    if (pLayer && !pLayer->IsCube() && !(pLayer->GetFlags() & FT_NOTFOUND) && pLayer->IsTextureLoaded())
    {
      const float t = iTimer ? iTimer->GetCurrTime() : 0.0f;
      dc.nTex4 = pLayer->GetSRV();
      dc.vTexMat0[3] = fmodf(Props.fLayer2Scroll[0] * t, 1.0f) - fmodf(Props.fScrollU * t, 1.0f);
      dc.vTexMat1[3] = fmodf(Props.fLayer2Scroll[1] * t, 1.0f) - fmodf(Props.fScrollV * t, 1.0f);
      if (Props.eLayer2 == ELayer2::AddGloss)
      {
        dc.nFlags2 |= DF2_ADD_TEX4;
        Set4(dc.vAddColor, 1, 1, 1, 0);
      }
      else
        dc.nFlags2 |= DF2_TEX4_LAYER;
    }
  }

  const int nFormat = Geom->nVertexFormat;
  const CFColor MatColor = GetMaterialColor(pRes);
  const float fOpacity = GetOpacity(pRes);
  // TemplDecalGlowSelfIllum with r_Quality_BumpMapping 3: the texture unlit, the gloss map added
  // twice; below as TemplDecalGlow.
  const bool bSelfIllum = Props.eGlow == EGlow::SelfIllum && CV_r_Quality_BumpMapping >= 3;
  const ELighting eLighting = bSelfIllum ? ELighting::None : Props.eLighting;
  // Lit as the fixed function lights a material (DF2_MATERIAL_LIGHT): the auto cube map, TemplDecalLight_SpecAdd.
  const bool bMaterialLight = Props.eEnvMap == EEnvMap::Auto || Props.eGlow == EGlow::LitGloss;
  Set4(dc.vAmbient, pObj->m_AmbColor.x, pObj->m_AmbColor.y, pObj->m_AmbColor.z, eLighting == ELighting::Vertex ? 1.0f : 2.0f);
  std::optional<D3D12_VERTEX_BUFFER_VIEW> TexCoord1, Tangents;
  uint32 nInstances = 1;
  // The bump refraction: the tangent frames under the normal map (an orthonormal frame about the
  // normal without them, General.hlsl).
  if ((dc.nFlags2 & DF2_CUBE_SHADER) && Props.BumpCube())
    Tangents = Geometry::GetTangentStream(pLB);

  // The ocean's grid (SetupOceanGrid): its depth, then the water over the view where it is (DrawOceanGrid).
  bool bOceanGrid = false;
  auto Draw = [&]()
  {
    if (m_pFrameDump && !m_bDepthPrepass && !m_bRayCaptureWalk)
      DumpDraw(dc, Key, pTex);
    const D3D12_VERTEX_BUFFER_VIEW *pTC1 = TexCoord1 ? &*TexCoord1 : nullptr, *pTangents = Tangents ? &*Tangents : nullptr;
    if (bOceanGrid)
      DrawOceanGrid(Key, dc, *Geom);
    else if (Geom->IsIndexed())
      DrawGeometry(Key, dc, Geom->Topology, Geom->VB, &Geom->IB, Geom->nNumIndices, Geom->nFirstIndex, Geom->nBaseVertex, pTC1, pTangents, nInstances,
                   PrevPos ? &*PrevPos : nullptr);
    else
      DrawGeometry(Key, dc, Geom->Topology, Geom->VB, nullptr, Geom->nNumVertices, Geom->nFirstVertex, 0, pTC1, pTangents, nInstances, PrevPos ? &*PrevPos : nullptr);
  };
  // An object lit in passes (FOB_ZPASS: the ambient and the light map; then for each light an
  // FOB_LIGHTPASS element with that light alone in m_DynLMMask and no ambient): the light passes
  // add their light over the first pass (see below).
  const bool bLightPass = (pObj->m_ObjFlags & FOB_LIGHTPASS) != 0;
  // A shadow map: the depth of the casters.
  if (m_bShadowMapPass)
  {
    if (bLightPass)
      return;
    if (!SetupShadowCasterDraw(Key, dc, it))
      return;
    // Into the slices of the sun's cascades it reaches, an instance each (DrawCascadeItems): the
    // world to each slice as WorldViewProj would be with its matrix.
    if (m_nCascadeInstances > 0)
    {
      for (int i = 0; i < m_nCascadeInstances; i++)
      {
        const int nSlice = m_CascadeInstances[i];
        const Matrix44 WorldToSlice = World * m_Cascades[nSlice].WorldToMap * m_ProjMatrix;
        memcpy(dc.mShadow[i], WorldToSlice.data, sizeof(dc.mShadow[i]));
        dc.nShadowTex[i] = (uint32)nSlice;
      }
      Key.bCascadeInstances = 1;
      nInstances = (uint32)m_nCascadeInstances;
    }
    Draw();
    return;
  }

  // The main view's opaque list into the path tracer's G-buffer (PathTrace.cpp): the path tracer lights the surfaces, the
  // passes of the lamps' light and of the terrain's under them and in the shadow are not drawn.
  const bool bPathDraw = m_pDevice->IsPathBound() && !m_bDepthPrepass && !m_bRayCaptureWalk;
  if (bPathDraw && (bLightPass || eDC == eDC_TerrainShadow || eDC == eDC_TerrainLight))
    return;

  // A fog volume over the object (FogVolumeAlpha, General.hlsl) where its first pass is: blended
  // objects where they are seen, by their alpha; alpha tested ones where the test passes. The cap
  // and the sea floor beyond the terrain from both sides.
  if (pFogVolume)
  {
    const bool bCap = eDC == eDC_FogLayer;
    const bool bBlended = eDC == eDC_AlphaBlend || IsBlendedVColor(eDC, pRes, pObj) || it.bFade;
    const float fAlphaRef = GetAlphaRef(pSh, pRes);
    const bool bAlphaTest = eDC == eDC_AlphaTest || eDC == eDC_AlphaTestVColor || fAlphaRef > 0;
    dc.nFlags &= (bBlended || bAlphaTest) ? (DF_TEX0 | DF_TEXMATRIX) : 0;
    dc.nFlags2 = DF2_FOG_VOLUME;
    if (bAlphaTest)
    {
      dc.nFlags |= DF_ALPHATEST;
      dc.fAlphaRef = fAlphaRef > 0 ? fAlphaRef : eDC == eDC_AlphaTestVColor ? 128.0f / 255.0f : 0.5f;
    }
    const CFColor &c = pFogVolume->Color;
    Set4(dc.vColor, c.r, c.g, c.b, bBlended && !it.bFade ? fOpacity * pObj->m_Color.a : 1.0f);
    // An object fading in or out: the fog by its alpha alone (as its first pass, below).
    if (it.bFade)
      dc.vEdgeFade[1] = FadeAlpha(pObj);
    Set4(dc.vParams0, pFogVolume->fFogLayerZ, FogVolume::Density(pFogVolume->fMaxFogDist), bCap ? 1.0f : 0.0f, bBlended ? 1.0f : 0.0f);
    Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA | (bBlended || bCap ? 0 : GS_DEPTHFUNC_EQUAL);
    if (bCap || eDC == eDC_WaterBottom)
      Key.nCull = R_CULL_NONE;
    Draw();
    return;
  }

  //! Sun and ambient, or the lightmap; vertex colours when there are no normals. The templates
  //! without lights get their colour from LitColor alone; the glow templates add their gloss map,
  //! the alpha glow ones their texture times its alpha, unlit.
  auto Light = [&]()
  {
    // TemplDecalLight_SpecAdd: its gloss map added to the texture before the light (also in the light passes).
    if (Props.eGlow == EGlow::LitGloss)
    {
      if (CTexture *pGloss = GetGlowMap(it.pRes); pGloss && (dc.nFlags & DF_TEX0))
      {
        dc.nFlags2 |= DF2_TEX4_LAYER;
        dc.nTex4 = pGloss->GetSRV();
        Set4(dc.vAddColor, 1, 0, 0, 0);
      }
    }
    else if (Props.eGlow == EGlow::Alpha && !bLightPass)
      dc.nFlags2 |= DF2_ALPHA_GLOW;
    else if (Props.eGlow != EGlow::None && !bLightPass)
    {
      if (CTexture *pGlow = GetGlowMap(it.pRes))
      {
        // The pulse: the game's wave of the gloss layer, a constant colour (clamped to 0 to 1).
        const float t = iTimer ? iTimer->GetCurrTime() : 0.0f;
        const float fPulse = Props.eGlow == EGlow::Pulse       ? std::clamp(0.75f + 0.75f * sinf(gf_PI * t), 0.0f, 1.0f)
                           : Props.eGlow == EGlow::PulseSlow ? std::clamp(0.95f + 0.75f * sinf(0.2f * gf_PI * t), 0.0f, 1.0f)
                           : bSelfIllum                      ? 2.0f
                                                             : 1.0f;
        // A piece of the sky (d3d12_HDRSkyPieces: a texture of the sky boxes, CTexture::m_bSky) is the sky, not a
        // lamp: its glow not made brighter, its light at most the game's white (DF2_HDR_CORE's cap vHdrCore.z), as the
        // original's target clips it. The opening of Training's cave's shaft (TemplDecalGlowSelfIllum, box_5.dds: the
        // texture plus twice its glow map, that times 1.9) was 3.7 times white, near 10 under the cave's exposure
        // (+1.5 EV), the sky outside 1: the bloom laid a blue halo over the rock and the boulder in front of it.
        const bool bSkyPiece = CV_d3d12_HDRSkyPieces > 0 && pDiffuse && pDiffuse->m_bSky && IsHdrTarget();
        const float g = fPulse * (bSkyPiece ? 1.0f : HdrBoost(CV_d3d12_HDRGlow));
        dc.nFlags2 |= DF2_ADD_TEX4;
        dc.nTex4 = pGlow->GetSRV();
        Set4(dc.vAddColor, g, g, g, 0);
        if (bSkyPiece)
        {
          dc.nFlags2 |= DF2_HDR_CORE;
          Set4(dc.vHdrCore, 1, 0, 1, 0);
        }
        // A lamp's glow brighter only as a whole colour (d3d12_HDRGlowHue): its brightest channel at most that.
        else if (const float fHue = HdrGlowHue(); fHue > 0)
        {
          dc.nFlags2 |= DF2_HDR_CORE;
          Set4(dc.vHdrCore, 1, 0, 0, fHue);
        }
      }
    }
    if (eLighting == ELighting::VColor)
      dc.nFlags |= DF_VCOLOR;
    if (eLighting == ELighting::Ambient || eLighting == ELighting::Ambient2 || eLighting == ELighting::None || eLighting == ELighting::VColor)
      return;
    if (!bLightPass && pSh->UsesLightmap() && pObj->m_nLMId > 0 && pObj->m_pLMTCBufferO && m_pTextures && m_pTextures->GetByID(pObj->m_nLMId))
      TexCoord1 = Geometry::GetTexCoordStream(pObj->m_pLMTCBufferO);
    if (TexCoord1)
    {
      // The light map is not tinted by the material's colour, only the ambient under it is
      // (LitColor is white).
      dc.nFlags |= DF_TEX1_LIGHTMAP;
      dc.nTex1 = m_pTextures->GetSRV(pObj->m_nLMId);
      dc.nSamplers |= XR_SAMPLER_LINEAR_CLAMP << 4;
      Set4(dc.vAmbient, dc.vAmbient[0] * MatColor.r, dc.vAmbient[1] * MatColor.g, dc.vAmbient[2] * MatColor.b, dc.vAmbient[3]);
      // A dot3 light map (bump mapping on): the dominant direction of its light beside it.
      if (pObj->m_nLMDirId > 0 && m_pTextures->GetByID(pObj->m_nLMDirId))
      {
        dc.nFlags |= DF_LIGHTMAP_DIR;
        dc.nTex2 = m_pTextures->GetSRV(pObj->m_nLMDirId);
      }
    }
    else if (HasNormal(nFormat))
    {
      dc.nFlags |= DF_LIGHTING;
      if (!m_bDepthPrepass && !m_bRayCaptureWalk)
        SetObjectLights(dc, pObj, World, pLB);
    }
    else if (HasColor(nFormat))
      dc.nFlags |= DF_VCOLOR;
    // d3d12_PixelLighting: an object with a light map gets the dynamic lights of its mask that the
    // light map does not have (no sun, no DLF_LM light; not one lit in passes, whose light passes
    // bring them), per pixel as the vertex lighting takes them and in place of the ambient under the
    // light map, as the original adds its vertex lighting there (DF2_LIGHTMAP_LIGHTS).
    if (CV_d3d12_PixelLighting && TexCoord1 && !(pObj->m_ObjFlags & FOB_ZPASS) && !bMaterialLight && HasNormal(nFormat) &&
        !m_bDepthPrepass && !m_bRayCaptureWalk)
    {
      const uint32 nFlags2 = dc.nFlags2;
      SetObjectLights(dc, pObj, World, pLB);
      dc.nFlags2 = nFlags2 | (dc.nLights ? DF2_LIGHTMAP_LIGHTS | DF2_VERTEX_LIGHTS | DF2_SMOOTH_FALLOFF : 0);
    }
    // Bump mapping on (r_Quality_BumpMapping): the materials of the bump, model and light diffuse
    // templates are lit per pixel, with the material's normal map over the leaf buffer's tangent
    // frames when it has one (also for the dot3 light maps). The normal maps' green runs along
    // the binormal (the direction of growing v). The specular templates add the highlights of the
    // lights' specular colours, with the material's specular colour (times the texture's alpha
    // for the gloss alpha ones).
    if (CV_r_Quality_BumpMapping > 0 && Props.bPixelLighting && (dc.nFlags & (DF_LIGHTING | DF_LIGHTMAP_DIR)))
    {
      if (dc.nFlags & DF_LIGHTING)
      {
        dc.nFlags |= DF_PIXEL_LIGHTING;
        if (Props.bSpecular && it.pRes && it.pRes->m_LMaterial)
        {
          const CFColor &Spec = it.pRes->m_LMaterial->Front.m_Specular;
          dc.nFlags |= DF_SPECULAR;
          Set4(dc.vSpecular, Spec.r, Spec.g, Spec.b, Props.bGlossAlpha ? 1.0f : 0.0f);
        }
      }
      CTexture *pBump = GetNormalMap(it.pRes);
      if (pBump && (Tangents = Geometry::GetTangentStream(pLB)))
      {
        dc.nFlags |= DF_BUMP;
        dc.nTex3 = pBump->GetSRV();
        dc.vParams1[1] = 1;
      }
      // d3d12_LightmapSpecular: over a dot3 light map the original's specular bump templates add the highlight of a
      // lamp baked into it (Research's cyan wall lamp on the cave's rock and the machines below it), with the material's
      // specular colour and the texture's alpha as the gloss; the diffuse ones (Research's concrete walls) have none.
      // The main view's draws only (not the paths' G-buffer nor the scene for rays).
      if (!(dc.nFlags & DF_LIGHTING) && CV_d3d12_LightmapSpecular && Props.bSpecular && !bPathDraw && !m_bDepthPrepass &&
          !m_bRayCaptureWalk && !(pObj->m_ObjFlags & FOB_ZPASS) && HasNormal(nFormat))
      {
        const CFColor Spec = it.pRes && it.pRes->m_LMaterial ? it.pRes->m_LMaterial->Front.m_Specular : CFColor(1, 1, 1, 1);
        if (AddLightmapLamps(dc, pObj, World, pLB))
        {
          dc.nFlags |= DF_SPECULAR;
          Set4(dc.vSpecular, Spec.r, Spec.g, Spec.b, 1);
        }
      }
    }
    // d3d12_PixelLighting: the other lit materials per pixel too, with the lights as their vertex
    // lighting has them (static objects falling off by the curve their attenuation is fitted to);
    // the auto cube map and SpecAdd keep the fixed function's lighting (DF2_MATERIAL_LIGHT, below).
    if (CV_d3d12_PixelLighting && (dc.nFlags & DF_LIGHTING) && !(dc.nFlags & DF_PIXEL_LIGHTING) && !bMaterialLight)
    {
      dc.nFlags |= DF_PIXEL_LIGHTING;
      dc.nFlags2 |= DF2_VERTEX_LIGHTS | (pObj->m_pCharInstance ? 0 : DF2_SMOOTH_FALLOFF);
    }
    // The RayMaster maps of the texture (PbrCompanion.h; Scene.cpp's WantsPbrMaps looked for them and asked for the
    // tangent frames), with bump mapping on, for a lit surface (not a character's: its tangents are the bind pose's).
    // Decided the same in every pass of the draw (the depth prepass binds the tangents as the main pass: its input layout).
    if (pDiffuse && (dc.nFlags & DF_TEX0) && CV_r_Quality_BumpMapping > 0 && (dc.nFlags & (DF_LIGHTING | DF_TEX1_LIGHTMAP)) &&
        !pObj->m_pCharInstance && !m_bRayCaptureWalk)
    {
      // r_PbrNormals: a material without a normal map gets the normals made from its texture, over the tangent frames as a
      // normal map (lit per pixel where it is so lit: the bump templates, d3d12_PixelLighting's others; a dot3 light map).
      CTexture *pNormals = pDiffuse->m_pPbrN;
      if (CV_r_PbrNormals && pNormals && pNormals->IsTextureLoaded() && !(dc.nFlags & DF_BUMP) && !(dc.nFlags2 & DF2_BUMP_OFFSET) &&
          !GetNormalMap(it.pRes))
      {
        if (!Tangents)
          Tangents = Geometry::GetTangentStream(pLB);
        if (Tangents)
        {
          dc.nFlags |= DF_BUMP;
          dc.nTex3 = pNormals->GetSRV();
          dc.vParams1[1] = 1;
        }
      }
      // r_Parallax: an opaque surface whose texture's height is not flat seen offset along the view by it, parallax
      // occlusion mapping (General.hlsl's ParallaxFetch): its texture, normal map and gloss layers read where the view
      // meets the height, r_ParallaxDepth deep from the hollows to the bumps; the reference height (0.5) not offset, so
      // the light map and the decals stay on its flat parts. Not alpha tested (the depth prepass, the fog pass and alpha
      // to coverage take the texture's alpha where the geometry is), not a decal, not of world coordinates nor point
      // sampled. The depth and the shadows stay the geometry's.
      // Its depth by the texture's material (r_ParallaxMaterials: none for glass and flesh).
      CTexture *pHeight = pDiffuse->m_pPbrM;
      const float fParallaxDepth = ParallaxDepthOf(*pDiffuse);
      if (fParallaxDepth > 0 && pHeight && !pHeight->m_bFlatHeight && pHeight->IsTextureLoaded() &&
          eDC == eDC_Opaque && GetAlphaRef(pSh, pRes) <= 0 && !pDiffuse->m_bPoint && (it.nSort & ~EFSLIST_MASK) != eS_Decal &&
          !(dc.nFlags & (DF_CUBE0 | DF_TEX0_ARRAY | DF_TEXGEN_WORLD | DF_DECAL_FADE)) &&
          !(dc.nFlags2 & (DF2_SHADER_FX | DF2_BUMP_OFFSET | DF2_GLOW_FALLOFF | DF2_CUBE_SHADER)))
      {
        if (!Tangents)
          Tangents = Geometry::GetTangentStream(pLB);
        if (Tangents)
        {
          dc.nParallax[0] = (uint32)pHeight->GetSRV();
          dc.nParallax[1] = (uint32)pDiffuse->GetSampler();
          dc.nParallax[2] = PARALLAX_MOST_STEPS;
          dc.nParallax[3] = (uint32)std::clamp(CV_r_ParallaxFilter, 0, PARALLAX_MOST_FILTER);
          Set4(dc.vParallax, fParallaxDepth, PARALLAX_FADE_FROM, PARALLAX_FADE_TO, PbrCompanion::FLAT_HEIGHT / 255.0f);
        }
      }
    }
    // The depth prepass: the vertex streams as above, without the lights. The draw's input layout
    // is the main pass's: in a pipeline without an object's tangents the GPU's compiler put some
    // of its pixels a step nearer than with them (fish under Steam's water).
    if (m_bDepthPrepass)
      return;
    // r_Skin: a character's face or head (its texture's file, PbrCompanion.h's IsSkin) lit per pixel as skin (General.hlsl,
    // Skin.hlsli): its light wrapped a little past the line where the light passes it, red the farthest, and with
    // DF_SPECULAR the broad highlight of skin's oil (its roughness by the texture's alpha, the gloss) in place of the
    // templates' plastic one; neither the RayMaster roughness nor the reflections by rays (the alpha is the gloss's
    // intensity, not smoothness). Also the paths' G-buffer's (its skin, PathGBufferSkin).
    const bool bSkin = CV_r_Skin && pDiffuse && pDiffuse->m_bSkin && (dc.nFlags & DF_PIXEL_LIGHTING) && !m_bRayCaptureWalk;
    if (bSkin)
    {
      Set4(dc.vSkin, 1, std::clamp(CV_r_SkinRoughness, 0.02f, 1.0f), std::clamp(CV_r_SkinRoughnessOily, 0.02f, 1.0f),
           std::max(CV_r_SkinScatter, 0.0f));
    }
    // r_PbrRoughness: a specular material's highlights by the roughness of its texture's RayMaster roughness map (BC4),
    // else of its material map (their red where the view meets the texture; General.hlsl's Specular, PbrSpecular.hlsli),
    // a character's too (no tangent frames needed). Not the scene for rays (the paths' highlights are their own).
    CTexture *pRough = !pDiffuse ? nullptr : pDiffuse->m_pPbrR && pDiffuse->m_pPbrR->IsTextureLoaded() ? pDiffuse->m_pPbrR : pDiffuse->m_pPbrM;
    if (CV_r_PbrRoughness && pRough && (dc.nFlags & DF_SPECULAR) && pRough->IsTextureLoaded() && !m_bRayCaptureWalk && !bSkin &&
        !(dc.nFlags & (DF_CUBE0 | DF_TEX0_ARRAY)))
    {
      dc.nPbr[0] = (uint32)pRough->GetSRV();
      dc.nPbr[1] = (uint32)pDiffuse->GetSampler();
    }
    // d3d12_RTPbrReflections: a lit metal or smooth one (by its maps' means) reflects the scene by rays in the object's
    // first pass (General.hlsl, XR_RAY_REFL; Draw.cpp takes it into the surfaces with rays); its roughness and
    // metalness the material map's red and green where the view meets it (a light mapped surface's first pass has no
    // highlight: its lamps' are in their passes). Its light passes (XR_PBR_LIGHT_PASS) trace none: their light on a
    // metal as much less as the first pass's diffuse.
    if (pDiffuse && PbrReflects(*pDiffuse) && (eDC == eDC_Opaque || eDC == eDC_AlphaTest) && !m_bRayCaptureWalk && !bSkin &&
        (dc.nFlags & (DF_LIGHTING | DF_TEX1_LIGHTMAP)) && !(dc.nFlags & (DF_CUBE0 | DF_TEX0_ARRAY)) && !(dc.nFlags2 & DF2_SHADER_FX))
    {
      dc.nPbr[1] = (uint32)pDiffuse->GetSampler();
      dc.nPbr[2] = (uint32)pDiffuse->m_pPbrM->GetSRV();
      dc.nPbr[3] = std::bit_cast<uint32>(std::clamp(CV_d3d12_RTPbrMetalDiffuse, 0.0f, 1.0f)) | (bLightPass ? XR_PBR_LIGHT_PASS : 0u);
    }
    // The sun hidden by the shadow maps of the object's casters; by the sun's cascades where they
    // reach (a light map by the live casters only: it has the shadows of the rest). The scene for
    // rays takes their flags: which casters hide the sun at its hits (RayShade.hlsli). A lit object
    // in the cascades' shadow as dark as the original's shadows on the terrain (DF2_SHADOW_TINT):
    // the game's light without the sun is the ambient colour alone, which the original's shadows
    // never leave an object; times the material's colour it is far darker than the light maps
    // around (Training's hut: the bloody papers on its floor, 0.31 times the ambient colour).
    if (dc.nFlags & (DF_LIGHTING | DF_TEX1_LIGHTMAP))
    {
      SetupShadowReceiver(dc, pObj);
      dc.nFlags2 |= CascadeReceiverFlags(!(dc.nFlags & DF_LIGHTING));
      if ((dc.nFlags & DF_LIGHTING) && (dc.nFlags2 & DF2_SUN_CASCADES))
        dc.nFlags2 |= DF2_SHADOW_TINT;
    }
  };

  //! What the texture is multiplied by besides the light: the material's colour (white under a
  //! light map), or for the templates without lights the object's ambient colour (twice for
  //! Ambient2) or white.
  auto LitColor = [&]() -> CFColor
  {
    const Vec3 &a = pObj->m_AmbColor;
    switch (eLighting)
    {
    case ELighting::Ambient:
      return CFColor(a.x, a.y, a.z, 1);
    case ELighting::Ambient2:
      return CFColor(2 * a.x, 2 * a.y, 2 * a.z, 1);
    case ELighting::None:
    case ELighting::VColor:
      return CFColor(1, 1, 1, 1);
    default:
      return (dc.nFlags & DF_TEX1_LIGHTMAP) ? CFColor(1, 1, 1, 1) : MatColor;
    }
  };

  // False: only the projected lights' passes below.
  bool bFirstPass = true;
  switch (eDC)
  {
  case eDC_Opaque:
  case eDC_AlphaTest:
  {
    Light();
    const CFColor Color = LitColor();
    Set4(dc.vColor, Color.r * pObj->m_Color.r, Color.g * pObj->m_Color.g, Color.b * pObj->m_Color.b, 1);
    // The auto cube map and SpecAdd are lit as the fixed function lights the material: the object's
    // ambient colour plus the material's colour times the lights, and the highlights of its specular
    // colour (SpecAdd's first pass in the original's trace: specular on, the material's 0.72 and power 29).
    if (bMaterialLight && (dc.nFlags & DF_LIGHTING))
    {
      const SLightMaterial *pMat = it.pRes ? it.pRes->m_LMaterial : nullptr;
      dc.nFlags2 |= DF2_MATERIAL_LIGHT;
      Set4(dc.vAmbient, pObj->m_AmbColor.x, pObj->m_AmbColor.y, pObj->m_AmbColor.z, 1);
      Set4(dc.vSpecular, pMat ? pMat->Front.m_Specular.r : 0, pMat ? pMat->Front.m_Specular.g : 0, pMat ? pMat->Front.m_Specular.b : 0, 0);
      dc.vParams3[0] = pMat ? pMat->Front.m_SpecShininess : 0;
    }
    if (eDC == eDC_AlphaTest || GetAlphaRef(pSh, pRes) > 0)
    {
      dc.nFlags |= DF_ALPHATEST;
      dc.fAlphaRef = GetAlphaRef(pSh, pRes) > 0 ? GetAlphaRef(pSh, pRes) : 0.5f;
    }
    // An object fading in or out by its distance (SRenderItem::bFade, d3d12_FadeBlend): laid over what is behind it by its
    // alpha (SRCALPHA, INVSRCALPHA), no depth writes; the texture's alpha its alpha test's alone, as the original's
    // ambient pass gives the object's alpha squared (FadeAlpha; the templates' texture alpha is their gloss: the crates
    // of Carrier's deck would have faded in through holes); its light passes added by it (below). Set up for the scene
    // for rays as drawn opaque: it stays there while it fades.
    if (it.bFade && !m_bRayCaptureWalk && !m_bSpritePass)
    {
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
      dc.vEdgeFade[1] = FadeAlpha(pObj);
    }
    break;
  }
  case eDC_AlphaBlend:
  {
    Light();
    const CFColor Color = LitColor();
    Set4(dc.vColor, Color.r * pObj->m_Color.r, Color.g * pObj->m_Color.g, Color.b * pObj->m_Color.b,
         (Props.bNoOpacity ? 1.0f : fOpacity) * pObj->m_Color.a);
    // Glass of opacity 1 is opaque, whatever its texture's alpha.
    const bool bOpaqueGlass = (Props.eEnvMap == EEnvMap::Glass || Props.eEnvMap == EEnvMap::GlassFixed) && dc.vColor[3] >= 1;
    if (!bOpaqueGlass)
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
    if (GetAlphaRef(pSh, pRes) > 0)
    {
      dc.nFlags |= DF_ALPHATEST;
      dc.fAlphaRef = GetAlphaRef(pSh, pRes);
    }
    break;
  }
  case eDC_AlphaTestVColor:
  case eDC_VColor:
  {
    // texture * vertex colour * 2 * the object's colour * the world colour; alpha * the object's
    // alpha squared * the opacity.
    dc.nFlags |= DF_VCOLOR | DF_VCOLOR_X2;
    const float a = pObj->m_Color.a;
    Set4(dc.vColor, pObj->m_Color.r * m_WorldColor[0], pObj->m_Color.g * m_WorldColor[1], pObj->m_Color.b * m_WorldColor[2], a * a * fOpacity);
    if (eDC == eDC_AlphaTestVColor)
    {
      dc.nFlags |= DF_ALPHATEST;
      dc.fAlphaRef = GetAlphaRef(pSh, pRes) > 0 ? GetAlphaRef(pSh, pRes) : 128.0f / 255.0f;
      // The leaves and the grass of the main view let the sun through, where the sun's cascades show it
      // (d3d12_FoliageTranslucency).
      if (CV_d3d12_FoliageTranslucency > 0 && !m_bHeatPass && CascadeReceiverFlags(false))
        dc.nFlags2 |= DF2_FOLIAGE;
    }
    // (with the path tracer the grass fading in or out is alpha tested, its alpha times the fade: it thins out; not the
    // water plants: Scene.cpp's PathTestsFadingPlant)
    if (IsBlendedVColor(eDC, pRes, pObj) && !(eDC == eDC_AlphaTestVColor && PathTestsFadingPlant(it)))
    {
      // Grass fading in or out, transparent plants: blended, no depth writes.
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
      dc.nFlags |= DF_ALPHATEST;
      dc.fAlphaRef = 1.0f / 255.0f;
    }
    break;
  }
  case eDC_Additive:
  {
    // The texture alone (times the object's ambient colour for TemplDecalAdd_VLight); TemplDecalAlphaAdd
    // the texture times the vertex colour, added by its alpha (SRCALPHA, ONE).
    // With r_HDRRendering brighter in its core than the game draws it (d3d12_HDRGlow), the stealth
    // effect not.
    // TemplMuzzleFlash_Auto (Training's bunker's shafts of sunlight) as the original's shader: twice the texture, its
    // planes fading out seen edge on (d3d12_MuzzleFlashAuto).
    const bool bEdgeFade = Props.bEdgeFade && CV_d3d12_MuzzleFlashAuto;
    const float s = GetColorScale(pSh, pObj) * (bEdgeFade ? 2.0f : 1.0f);
    const CFColor Color = eLighting == ELighting::Ambient ? LitColor() : CFColor(1, 1, 1, 1);
    // TemplDecalAdd (and _VLight) with a material's opacity below 1 (d3d12_DecalAddOpacity): transparent instead, as
    // the opaque classes and the modulated decals: its colour laid over the frame by the texture's alpha times the
    // opacity (SRCALPHA, INVSRCALPHA), not added. The original's trace of Research's cave cobweb (the level's material
    // "Cave.cave_web", opacity 0.99): colour the texture, alpha the texture's * 0.99, blended so; added, its dark grey
    // texture lit the rock behind it as a bright card with straight edges.
    if (fOpacity < 1.0f && CV_d3d12_DecalAddOpacity > 0 && eLighting != ELighting::VColor && !Props.bStealth && IsDecalAdd(pSh))
    {
      Set4(dc.vColor, s * Color.r, s * Color.g, s * Color.b, fOpacity * std::clamp(pObj->m_Color.a, 0.0f, 1.0f));
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
      break;
    }
    Set4(dc.vColor, s * Color.r, s * Color.g, s * Color.b, 1);
    if (bEdgeFade)
      dc.vEdgeFade[0] = 1;
    Key.nState = GS_BLSRC_ONE | GS_BLDST_ONE;
    if (eLighting == ELighting::VColor)
    {
      dc.nFlags |= DF_VCOLOR;
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONE;
    }
    if (!Props.bStealth)
      SetHdrCore(dc, CV_d3d12_HDRGlow, Key.nState);
    break;
  }
  case eDC_Modulate:
  {
    // A material's opacity below 1 makes the decal transparent, as for the opaque classes: the
    // texture laid over the frame by its alpha times the opacity (SRCALPHA, INVSRCALPHA), unlit,
    // not multiplied in. Research's sign "SUB-LEVEL 1" (black, its letters in the alpha, opacity
    // 0.15) leaves its 10 x 5 m of the wall lit with light letters, as in the original.
    if (fOpacity < 1.0f)
    {
      Set4(dc.vColor, 1, 1, 1, fOpacity * std::clamp(pObj->m_Color.a, 0.0f, 1.0f));
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
      break;
    }
    // The texture multiplied into the frame (DESTCOLOR, ZERO), no depth writes; an object fading
    // out (its colour's alpha a below 1) fades the decal towards white: saturate(texture + 1 - a).
    dc.nFlags2 |= DF2_MODULATE;
    Set4(dc.vColor, 1, 1, 1, 1);
    Set4(dc.vAddColor, 0, 0, 0, 1 - std::clamp(pObj->m_Color.a, 0.0f, 1.0f));
    Key.nState = GS_BLSRC_DSTCOL | GS_BLDST_ZERO;
    break;
  }
  case eDC_Terrain:
  {
    // The sector texture over the sector: u = y * s + u0, v = x * s + v0 from the element's custom
    // data (u0, v0, s): s = 1 / 64 and the sector's corner with its own texture; the far sectors and
    // the low detail terrain get the texture of the whole terrain with s = 1 / terrain size and 0 (the low detail
    // terrain 1).
    // Without custom data: the corner of the sector's vertices. (m_nCountCustomData is not set for
    // the sectors.)
    const float *pCD = (const float *)pLeaf->m_CustomData;
    float fScale = 1.0f / TERRAIN_SECTOR_SIZE, fU0 = 0, fV0 = 0;
    if (pCD && pCD[2] > 0)
    {
      fU0 = pCD[0];
      fV0 = pCD[1];
      fScale = pCD[2];
      // The texture of the whole terrain: the low detail terrain's comes with 1 added to u and v (a whole texture
      // further, which the original's wrapping sampler does not see); clamped to the edge as the sectors, it took the
      // texture's corner, one flat colour for all the far land (the hills fogged flat behind the trees on them).
      if (fScale < 1.0f / TERRAIN_SECTOR_SIZE)
      {
        fU0 -= floorf(fU0);
        fV0 -= floorf(fV0);
      }
    }
    else
    {
      float x0 = 0, y0 = 0;
      GetSectorCorner(pLB, x0, y0);
      fU0 = -y0 * fScale;
      fV0 = -x0 * fScale;
    }
    dc.nFlags |= DF_TEXGEN_WORLD;
    dc.nFlags &= ~DF_TEXMATRIX;
    Set4(dc.vTexGenU, 0, fScale, 0, fU0);
    Set4(dc.vTexGenV, fScale, 0, 0, fV0);
    Set4(dc.vColor, m_WorldColor[0], m_WorldColor[1], m_WorldColor[2], 1);
    if (pTex)
      dc.nSamplers = (dc.nSamplers == XR_SAMPLER_POINT_WRAP || dc.nSamplers == XR_SAMPLER_POINT_CLAMP) ? XR_SAMPLER_POINT_CLAMP : XR_SAMPLER_LINEAR_CLAMP;
    // The sun's cascades: the shadows of the live casters (its texture has the others'), in the
    // colour of the engine's shadows on the terrain, which fade out where the cascades reach.
    if (const uint32 nCascades = CascadeReceiverFlags(true))
      dc.nFlags2 |= nCascades | DF2_SHADOW_TINT;
    // With the shader "terrain" (the terrain's detail layers on) a sector gets no detail texture
    // but its cliff texture where the cliffs are: the engine puts it into the element's custom
    // texture binds 1 and 2, projected on two planes, with the texture coordinates of each in the
    // custom data after the sector's (u then v, 4 floats each, w unused), and marks the cliff
    // vertices of bind 1 with red, those of bind 2 with green in the vertex colour. Colour =
    // 2 * sector * world colour * lerp(1, 2 * cliff, weight) for each.
    if (nFormat != VERTEX_FORMAT_P3F && it.pShader && !strcmp(it.pShader->GetName(), "terrain"))
    {
      dc.nFlags |= DF_TERRAIN_CLIFF;
      const float *pCustom = (const float *)pLeaf->m_CustomData;
      float *pTexGen[4] = { dc.vParams0, dc.vParams1, dc.vParams2, dc.vParams3 };
      for (int i = 0; i < 2; i++)
      {
        CTexture *pCliff = pCustom && pLeaf->m_CustomTexBind[1 + i] > 0 && m_pTextures ? m_pTextures->GetByID(pLeaf->m_CustomTexBind[1 + i]) : nullptr;
        if (!pCliff)
          continue;
        dc.vTexGen1V[i] = 1;
        (i ? dc.nTex3 : dc.nTex2) = pCliff->GetSRV();
        for (int k = 0; k < 2; k++)
          Set4(pTexGen[i * 2 + k], pCustom[4 + i * 8 + k * 4], pCustom[5 + i * 8 + k * 4], pCustom[6 + i * 8 + k * 4], 0);
      }
      break;
    }
    // The sectors also get the detail texture, repeated every r_DetailScale metres:
    // u = y / scale, v = x / scale, colour = 2 * sector * world colour + detail - 0.5.
    CTexture *pDetail = nFormat != VERTEX_FORMAT_P3F ? GetDetailTexture() : nullptr;
    if (pDetail)
    {
      const float fDetail = 1.0f / std::max(CV_r_DetailScale, 0.01f);
      dc.nFlags |= DF_TEX1 | DF_TEX1_DETAIL | DF_TEXGEN1_WORLD;
      dc.nTex1 = pDetail->GetSRV();
      dc.nSamplers = (dc.nSamplers & 15) | (XR_SAMPLER_LINEAR_WRAP << 4);
      Set4(dc.vTexGen1U, 0, fDetail, 0, 0);
      Set4(dc.vTexGen1V, fDetail, 0, 0, 0);
    }
    break;
  }
  case eDC_TerrainLayer:
  {
    // A detail layer of the terrain near the camera (world positions, the terrain normal, the
    // layer's weight in the vertex alpha): the layer's texture coordinates from the world position
    // with the element's custom data (u row in floats 0..2, v row in 4..6, the layer's own scale;
    // u = y / 4, v = x / 4 without it), the weight faded out from a quarter of the distance in float
    // 3 of the custom data to that distance (13 to 52 m; r_DetailDistance to twice that without
    // it), multiplied in twice (DESTCOLOR, SRCCOLOR); no depth writes, lifted towards the viewer
    // as the original lifts it (DF_DETAIL_LAYER in General.hlsl). A layer with a material of
    // its own (the template "terrainlayer": the cliffs, projected on a vertical plane, one element
    // for each plane) is the material's diffuse texture, bump mapped with its normal map
    // (EFTT_NORMALMAP, else EFTT_BUMP): the sun's light on the bumps relative to its light on the
    // terrain's own normal, which the terrain's texture already has; its weight fades out linearly
    // from the camera to the distance in float 3 (156 m).
    if (!pTex || !CV_r_DetailTextures)
      return;
    CTexture *pBump = GetNormalMap(it.pRes);
    float fStart = std::max(CV_r_DetailDistance, 0.01f), fEnd = 2 * fStart;
    if (const float *pCustom = (const float *)pLeaf->m_CustomData; pCustom && pCustom[3] > 0)
    {
      fEnd = pCustom[3];
      fStart = it.pRes ? 0 : fEnd / 4;
    }
    dc.nFlags = (dc.nFlags & ~DF_TEXMATRIX) | DF_TEX0 | DF_TEXGEN_WORLD | DF_VCOLOR | DF_DETAIL_LAYER;
    if (const float *pCustom = (const float *)pLeaf->m_CustomData)
    {
      Set4(dc.vTexGenU, pCustom[0], pCustom[1], pCustom[2], 0);
      Set4(dc.vTexGenV, pCustom[4], pCustom[5], pCustom[6], 0);
    }
    else
    {
      Set4(dc.vTexGenU, 0, 0.25f, 0, 0);
      Set4(dc.vTexGenV, 0.25f, 0, 0, 0);
    }
    Set4(dc.vParams0, fStart, fEnd, 1.0f / (fEnd - fStart), 0);
    dc.nSamplers = XR_SAMPLER_LINEAR_WRAP;
    if (pBump)
    {
      // Ambient 0.3; the normal maps' green runs against the v row.
      dc.nFlags |= DF_DETAIL_BUMP;
      dc.nTex1 = pBump->GetSRV();
      dc.nSamplers |= XR_SAMPLER_LINEAR_WRAP << 4;
      Set4(dc.vParams1, 0.3f, -1, 0, 0);
    }
    Key.nState = GS_BLSRC_DSTCOL | GS_BLDST_SRCCOL;
    break;
  }
  case eDC_Decal:
  {
    // A decal on a static object (a "BigDecal" buffer: the indices of the owner's triangles it
    // covers, over the owner's vertices, with the owner's matrix): the texture the buffer was
    // given, its coordinates from the position in the owner's object space with the u and v
    // planes in floats 0..3 and 4..7 of the element's custom data, clamped to the edge; colour
    // and alpha as the texture has them, the alpha fading out from the centre to the circle
    // inside the square (0.5 at half the radius), blended over the owner where alpha > 0, both
    // sides, no depth writes. The planes go to world space for the texgen.
    const float *pCustom = (const float *)pLeaf->m_CustomData;
    if (!pTex || !pCustom)
      return;
    const Matrix44 Inv = GetInverted44(World);
    float *pRows[2] = { dc.vTexGenU, dc.vTexGenV };
    for (int r = 0; r < 2; r++)
      for (int i = 0; i < 4; i++)
        pRows[r][i] = Inv(i, 0) * pCustom[r * 4] + Inv(i, 1) * pCustom[r * 4 + 1] + Inv(i, 2) * pCustom[r * 4 + 2] + Inv(i, 3) * pCustom[r * 4 + 3];
    dc.nFlags = (dc.nFlags & ~DF_TEXMATRIX) | DF_TEXGEN_WORLD | DF_DECAL_FADE | DF_ALPHATEST;
    dc.fAlphaRef = 1.0f / 255.0f;
    dc.nSamplers = XR_SAMPLER_LINEAR_CLAMP;
    Set4(dc.vColor, 1, 1, 1, 1);
    Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
    Key.nCull = R_CULL_NONE;
    Key.bDepthBias = 1;
    break;
  }
  case eDC_TerrainShadow:
  {
    // The shadow of casters on a terrain sector ("EntityShadowOnTerrain": triangles of the
    // sector under the casters, over the sector's vertices; the object's m_pShadowCasters lists
    // the casters): the sector's texture (the one the buffer was given) at the sector's texture
    // coordinates (u = y * float 2 + float 0, v = x * float 2 + float 1 of the custom data) as the
    // terrain draws it (twice the world colour) times the object's colour (the terrain in the
    // shadow), blended over the terrain where the casters' maps hide the sun, the more weakly the
    // farther behind its casters (by the depth across the map's range); no depth writes, before
    // the detail layers. Where the sun's cascades shadow the terrain the pass leaves it (alpha 0):
    // not drawn where all its triangles are there.
    const float *pCustom = (const float *)pLeaf->m_CustomData;
    if (!pTex || !pCustom || !SetupShadowReceiver(dc, pObj))
      return;
    dc.nFlags = (dc.nFlags & ~DF_TEXMATRIX) | DF_TEXGEN_WORLD | DF_SHADOW_PASS | DF_ALPHATEST;
    dc.fAlphaRef = 1.0f / 255.0f;
    dc.vShadowParams[1] = 1;
    dc.nFlags2 |= CascadeReceiverFlags(false);
    Vec3 vMin, vMax;
    if ((dc.nFlags2 & DF2_SUN_CASCADES) && !(dc.nFlags & DF_SHADOW_DEBUG) && GetTrianglesBox(pLB, pLeaf->m_pChunk, vMin, vMax) &&
        IsWithinCascades(World, vMin, vMax))
      return;
    Set4(dc.vTexGenU, 0, pCustom[2], 0, pCustom[0]);
    Set4(dc.vTexGenV, pCustom[2], 0, 0, pCustom[1]);
    Set4(dc.vColor, 2 * m_WorldColor[0] * pObj->m_Color.r, 2 * m_WorldColor[1] * pObj->m_Color.g, 2 * m_WorldColor[2] * pObj->m_Color.b, 1);
    dc.nSamplers = XR_SAMPLER_LINEAR_CLAMP;
    Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
    if (dc.nFlags & DF_SHADOW_DEBUG)
      dc.nFlags &= ~DF_ALPHATEST;
    break;
  }
  case eDC_TerrainLight:
  {
    // The terrain under dynamic lights ("Dynamic": triangles of a sector near the lights, over the
    // sector's vertices; the lights in the object's m_DynLMMask): the sector's texture at the
    // sector's texture coordinates (as eDC_TerrainShadow) as 0.75 * texture + 0.25, lit by the
    // point lights alone per pixel with the vertex normal, falling off as saturate(1 - (d / R)^2),
    // added to the picture without depth writes, fogged towards black; the projected lights below.
    const float *pCustom = (const float *)pLeaf->m_CustomData;
    if (!(dc.nFlags & DF_TEX0) || !pCustom || !HasNormal(nFormat))
      return;
    dc.nFlags = DF_TEX0 | DF_TEXGEN_WORLD | DF_LIGHTING | DF_PIXEL_LIGHTING;
    dc.nFlags2 = DF2_NO_SUN | DF2_TERRAIN_LIGHT | DF2_FOG_BLACK;
    Set4(dc.vTexGenU, 0, pCustom[2], 0, pCustom[0]);
    Set4(dc.vTexGenV, pCustom[2], 0, 0, pCustom[1]);
    Set4(dc.vColor, 1, 1, 1, 1);
    Set4(dc.vAmbient, 0, 0, 0, 1);
    dc.nSamplers = XR_SAMPLER_LINEAR_CLAMP;
    SetObjectLights(dc, pObj, World, pLB);
    Key.nState = GS_BLSRC_ONE | GS_BLDST_ONE;
    bFirstPass = dc.nLights > 0;
    break;
  }
  case eDC_Water:
    // Not in its own reflection; in the environment cubes only the ocean (SetupWaterDraw).
    if (m_bReflectionPass || !SetupWaterDraw(Key, dc, it))
      return;
    // The ocean's grid raised to the waves in place of the game's flat disc (d3d12_WaterGeometry; OceanGrid.cpp).
    // It writes the depth: the waves' faces hidden behind a nearer crest are not drawn over it.
    if (std::optional<SGeomDraw> Grid = SetupOceanGrid(dc, it, pLB))
    {
      Geom = Grid;
      Key.nState = GS_DEPTHWRITE;
      bOceanGrid = true;
    }
    // The surface stays where it is, though the ocean's ring follows the camera.
    SetStaticMotion(dc);
    pTex = nullptr;
    break;
  case eDC_WaterBeach:
    if (m_bReflectionPass || m_bEnvCubePass || !SetupBeachDraw(Key, dc, 0, Props.bBeachFaint))
      return;
    pTex = Props.bBeachFaint ? m_pBeachFaintTexture : m_pBeachTexture;
    break;
  case eDC_WaterBottom:
    SetupWaterBottomDraw(Key, dc, (dc.nFlags & DF_TEX0) ? pTex : nullptr);
    break;
  case eDC_Caustics:
    if (!SetupCausticsDraw(Key, dc, it))
      return;
    pTex = nullptr;
    break;
  case eDC_ScopeLens:
    if (!SetupScopeLensDraw(Key, dc, it, WorldViewProj))
      return;
    pTex = nullptr;
    break;
  case eDC_ScreenTex:
    if (!SetupScreenTexDraw(Key, dc))
      return;
    dc.vColor[3] = (Props.bNoOpacity ? 1.0f : fOpacity) * pObj->m_Color.a;
    if (dc.vColor[3] < 1)
      Key.nState = GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
    pTex = nullptr;
    break;
  case eDC_ScreenBump:
    if (!SetupScreenBumpDraw(Key, dc, it, pDiffuse))
      return;
    pTex = nullptr;
    break;
  case eDC_Mirror:
    // Not in its own picture.
    if (m_bMirrorPass || !SetupMirrorDraw(Key, dc, it, pDiffuse))
      return;
    dc.vColor[3] = GetResourceFloat(it.pRes, "Opacity", fOpacity) * pObj->m_Color.a;
    pTex = nullptr;
    break;
  case eDC_ShaderFx:
  case eDC_ShaderFxBlend:
    // The scene for rays (the opaque ones, the rainbow and cartoon shading): lit as an opaque template, its effect
    // being the raster's.
    if (m_bRayCaptureWalk)
    {
      Light();
      const CFColor Color = LitColor();
      Set4(dc.vColor, Color.r * pObj->m_Color.r, Color.g * pObj->m_Color.g, Color.b * pObj->m_Color.b, 1);
      break;
    }
    if (bLightPass || !SetupTemplateFxDraw(Key, dc, it, Props, pDiffuse))
      return;
    if (Props.eFx == ETemplateFx::Iridescence && dc.vParams1[1] > 0 && !(Tangents = Geometry::GetTangentStream(pLB)))
      dc.vParams1[1] = 0;
    pTex = nullptr;
    break;
  default:
    return;
  }
  // A light pass: the light alone (no ambient, sun or light map), added where the first pass is
  // (blended objects: where they are seen, by their alpha), fogged towards black. A projected
  // light's is the projector's draw below (SetObjectLights leaves those lights out), so a light pass
  // with no other light draws nothing of its own: Treehouse's corridor, light mapped and lit in
  // passes, has each of its lamps (projectors casting shadow volumes) in a pass of its own.
  const bool bItemBlended = (Key.nState & GS_BLEND_MASK) != 0;
  if (bLightPass)
  {
    if (!(dc.nFlags & DF_LIGHTING))
      return;
    bFirstPass = bFirstPass && dc.nLights > 0;
    dc.nFlags &= ~(DF_SHADOWS | DF_SHADOW_DEBUG);
    dc.nFlags2 = (dc.nFlags2 & ~(DF2_SUN_CASCADES | DF2_CASCADES_LIVE | DF2_SHADOW_TINT)) | DF2_NO_SUN | DF2_FOG_BLACK;
    Set4(dc.vAmbient, 0, 0, 0, dc.vAmbient[3]);
    Key.nState = bItemBlended ? GS_BLSRC_SRCALPHA | GS_BLDST_ONE : GS_BLSRC_ONE | GS_BLDST_ONE | GS_DEPTHFUNC_EQUAL;
  }
  // An added draw fogged towards black (as the sprites, DrawSprites).
  if (m_bFog)
  {
    dc.nFlags |= DF_FOG;
    if ((Key.nState & GS_BLDST_MASK) == GS_BLDST_ONE)
      dc.nFlags2 |= DF2_FOG_BLACK;
  }
  // Under the ocean, after the light in its water (DrawUnderwater): that light over the colour (the plants in the water).
  if (m_bUnderDrawn && it.eList == eRL_Blended)
    SetUnderwaterFog(dc, Key.nState);
  // The picture of a far vegetation sprite: where the object is, whatever the texture's alpha.
  if (m_bSpritePass)
    dc.nFlags |= DF_ALPHA_ONE;
  // While the ambient occlusion's target is bound (General.hlsl, XR_AMBIENT): the ambient light's
  // part of a colour the shader cannot tell from its lighting, the light baked into the terrain and
  // the vegetation; all of it for the templates lit by the ambient colour alone and the terrain's
  // shadow.
  if (!bLightPass && m_pDevice->IsAmbientBound())
  {
    if (eDC == eDC_Terrain || eDC == eDC_VColor || eDC == eDC_AlphaTestVColor)
      dc.nFlags2 |= DF2_AO_BAKED;
    else if (eDC == eDC_TerrainShadow || ((eDC == eDC_Opaque || eDC == eDC_AlphaTest || eDC == eDC_AlphaBlend) &&
                                          (eLighting == ELighting::Ambient || eLighting == ELighting::Ambient2)))
      dc.nFlags2 |= DF2_AO_ALL;
  }
  // The path tracer's material of the draw, in the scene for rays (SRayInstance, Shaders/PathShade.hlsli) and in its
  // G-buffer (Shaders/PathGBuffer.hlsli): the terrain, the vegetation, the templates lit by the ambient colour alone
  // with the object's colour as the albedo, the decals as the surfaces under them, those without lights unlit. The
  // albedo is the colour the light 1 of the game's lighting gives: a draw lit with the scale s (DF_LIGHTING's
  // vAmbient.w; 1 for the fixed function's material light) has s / 2 of its colour (its sun and lamps are s / 2 of
  // the others'). The material's specular colour. The game's ambient light on it (CD3D12RayScene::PathAmbient; the
  // templates lit by the ambient colour alone: that colour, twice for Ambient2; the terrain, whose light is in its
  // texture and whose ambient colour is white, unused: the outdoor ambient, as the sky), which the paths fill in with.
  const bool bRayMaterial = bFirstPass && !bLightPass && m_pRayScene && (m_pRayScene->IsCapturing() || m_pRayScene->IsCapturingReflection());
  const bool bPathMaterial = bFirstPass && bPathDraw;
  uint32 nMaterial = XR_PT_MAT_LIT;
  float vAlbedo[4], vSpecular[4] = {}, vPathAmbient[3] = {};
  if (bRayMaterial || bPathMaterial)
  {
    memcpy(vAlbedo, dc.vColor, sizeof(vAlbedo));
    CD3D12RayScene::PathAmbient(dc, vPathAmbient);
    if (eLighting == ELighting::Ambient2)
      for (float &a : vPathAmbient)
        a *= 2;
    if (eDC == eDC_Terrain)
    {
      nMaterial = XR_PT_MAT_TERRAIN;
      I3DEngine *p3D = iSystem ? iSystem->GetI3DEngine() : nullptr;
      const Vec3 vOutdoor = p3D ? p3D->GetOutdoorAmbientColor() : Vec3(0, 0, 0);
      memcpy(vPathAmbient, &vOutdoor.x, sizeof(vPathAmbient));
    }
    else if (dc.nFlags & DF_VCOLOR_X2)
      nMaterial = XR_PT_VEGETATION_MATERIAL(dc.nFlags);
    else if (eLighting == ELighting::Ambient || eLighting == ELighting::Ambient2)
      Set4(vAlbedo, pObj->m_Color.r, pObj->m_Color.g, pObj->m_Color.b, dc.vColor[3]);
    else if (eDC == eDC_Decal)
      nMaterial = XR_PT_MAT_LIT;
    else if (!(dc.nFlags & (DF_LIGHTING | DF_TEX1_LIGHTMAP)))
      nMaterial = XR_PT_MAT_UNLIT;
    else if (dc.nFlags & DF_LIGHTING)
    {
      for (int c = 0; c < 3; c++)
        vAlbedo[c] *= dc.vAmbient[3] / 2;
    }
    // (Not the light map lamps' highlights of d3d12_LightmapSpecular, the raster's alone.)
    if ((dc.nFlags & (DF_SPECULAR | DF_TEX1_LIGHTMAP)) == DF_SPECULAR)
      Set4(vSpecular, dc.vSpecular[0], dc.vSpecular[1], dc.vSpecular[2], 32);
    else if (dc.nFlags2 & DF2_MATERIAL_LIGHT)
      Set4(vSpecular, dc.vSpecular[0], dc.vSpecular[1], dc.vSpecular[2], dc.vParams3[0]);
    if (nMaterial == XR_PT_MAT_UNLIT)
      memset(vPathAmbient, 0, sizeof(vPathAmbient));
  }
  if (bRayMaterial)
    m_pRayScene->SetCaptureMaterial(nMaterial, vAlbedo, vSpecular, vPathAmbient, pDiffuse && pDiffuse->m_bSky);
  // Into the G-buffer: a surface the path tracer lights without its light (no sun, ambient, lamps or light map), its
  // colour the albedo (General.hlsl, XR_PT); the sun's visibility from all the casters (its shadow maps, the sun's
  // cascades, the mask by rays), which the composite takes (none where the raster has no sun, DF2_NO_SUN); the game's
  // ambient light on it in vAmbient.rgb (unused once its light is off) and a lit object's fill lights as its lights
  // (SetPathFillLights), which the paths fill in with; the colour of its highlights in vSpecular (rgb, w > 0: times
  // texture 0's alpha), which CSSpecular lights: the raster's 2 * vSpecular * gloss of DF_SPECULAR lit per pixel, the
  // fixed function's material light about as much (vSpecular, its power taken as the raster's), half of it.
  if (bPathMaterial && nMaterial != XR_PT_MAT_UNLIT)
  {
    const uint32 nNoSun = dc.nFlags2 & DF2_NO_SUN;
    // A lit object's shadow as the raster's (DF2_SHADOW_TINT: the ambient light the paths fill in with at least its lit
    // light times the tint where the sun is hidden).
    const uint32 nTint = (dc.nFlags2 & DF2_SHADOW_TINT) && (dc.nFlags & DF_LIGHTING) && !nNoSun ? DF2_SHADOW_TINT : 0;
    const bool bLit = (dc.nFlags & DF_LIGHTING) && dc.nLights > 0;
    float vPathSpecular[4] = {};
    if ((dc.nFlags & (DF_LIGHTING | DF_PIXEL_LIGHTING | DF_SPECULAR)) == (DF_LIGHTING | DF_PIXEL_LIGHTING | DF_SPECULAR))
      memcpy(vPathSpecular, dc.vSpecular, sizeof(vPathSpecular));
    else if ((dc.nFlags & DF_LIGHTING) && (dc.nFlags2 & DF2_MATERIAL_LIGHT))
      Set4(vPathSpecular, dc.vSpecular[0] / 2, dc.vSpecular[1] / 2, dc.vSpecular[2] / 2, 0);
    // d3d12_PTLightMaps: its light map stays, its light into the G-buffer's own target (General.hlsl, XR_PT), not the colour.
    const uint32 nLightmap = CV_d3d12_PTLightMaps > 0 ? dc.nFlags & (DF_TEX1_LIGHTMAP | DF_LIGHTMAP_DIR) : 0;
    dc.nFlags &= ~(DF_LIGHTING | DF_PIXEL_LIGHTING | DF_SPECULAR | DF_SHADOW_DEBUG | DF_TEX1_LIGHTMAP | DF_LIGHTMAP_DIR);
    dc.nFlags |= nLightmap;
    dc.nFlags2 &= ~(DF2_MATERIAL_LIGHT | DF2_VERTEX_LIGHTS | DF2_SMOOTH_FALLOFF | DF2_LIGHTMAP_LIGHTS | DF2_SUN_CASCADES | DF2_CASCADES_LIVE |
                    DF2_SHADOW_TINT | DF2_FOLIAGE | DF2_AO_BAKED | DF2_AO_ALL | DF2_NO_SUN);
    dc.nFlags2 |= (nNoSun ? nNoSun : CascadeReceiverFlags(false) | nTint) | (((nMaterial + 1) & 3) << DF2_PT_SHIFT);
    memcpy(dc.vColor, vAlbedo, 3 * sizeof(float));
    memcpy(dc.vAmbient, vPathAmbient, sizeof(vPathAmbient));
    memcpy(dc.vSpecular, vPathSpecular, sizeof(vPathSpecular));
    // d3d12_PTLeafLight: a leaf's light no less than the raster's (VegetationLight.h: on both sides the ambient twice and the
    // sun times |N.L|, on one the ambient and the sun twice times N.L).
    float vBakeAmbient[3], vBakeSun[3];
    if (nMaterial == XR_PT_MAT_VEGETATION && CV_d3d12_PTLeafLight && Geometry::UnlitVegetationLight(pLB, vBakeAmbient, vBakeSun))
    {
      const bool bTwoSided = GetCullMode(pSh, pRes) == eCULL_None;
      for (int c = 0; c < 3; c++)
        VegetationLight::RasterTerms(vBakeAmbient[c], vBakeSun[c], bTwoSided, dc.vLeafLight[c], dc.vLeafSun[c]);
      dc.vLeafLight[3] = 1;
      dc.vLeafSun[3] = bTwoSided ? 1.0f : 0.0f;
    }
    // Its fill lights, which General.hlsl adds to that ambient light (SetPathFillLights), where the raster lit it with
    // its lights; no other light.
    if (bLit)
      SetPathFillLights(dc, pObj, World, pLB);
    else
      dc.nLights = 0;
  }
  // With the path tracer the vegetation's colours are baked unlit (Geometry::SetUnlitVegetation): its draws the paths do
  // not light (the plants blended after the water, the water's reflection, the cubes) take the light its colours had lit,
  // on the mean over its vertices (d3d12_PTVegetationGain; the scene for rays took the albedo above).
  float vGain[3];
  if (!bPathMaterial && (eDC == eDC_VColor || eDC == eDC_AlphaTestVColor) && CV_d3d12_PTVegetationGain > 0 && WantsPathTracing() &&
      Geometry::UnlitVegetationGain(pLB, vGain))
    for (int c = 0; c < 3; c++)
      dc.vColor[c] *= vGain[c];
  // d3d12_PTDecalLight: a draw lit by its light map (and the ambient under it) after the paths, over a surface they lit
  // (a decal blended over its hull): the paths' light of that surface in the raster's ratio (General.hlsl's PathDecalFactor).
  if (bFirstPass && !bPathMaterial && !bLightPass && (dc.nFlags & DF_TEX1_LIGHTMAP) && !(dc.nFlags2 & DF2_LIGHTMAP_LIGHTS))
    SetPathDecalLight(dc);
  if (bFirstPass)
    Draw();
  if (bRayMaterial)
    m_pRayScene->ClearCaptureMaterial();
  if (m_bDepthPrepass || m_bRayCaptureWalk)
    return;
  // The beach: the other waves and the wet sand.
  for (int nPass = 1; eDC == eDC_WaterBeach && nPass <= BEACH_WAVES && SetupBeachDraw(Key, dc, nPass, Props.bBeachFaint); nPass++)
  {
    if (m_bFog)
      dc.nFlags |= DF_FOG;
    Draw();
  }
  // The fur's shells over its model (TemplateFx.cpp), the nearest last.
  if (eDC == eDC_ShaderFxBlend && Props.eFx == ETemplateFx::Fur && !bPathDraw)
  {
    for (int n = 1; n <= FUR_SHELLS; n++)
    {
      SetupFurShell(Key, dc, n);
      Draw();
    }
  }

  // The projected lights of the object's m_DynLMMask (DLF_PROJECT with an image, a cube with the
  // picture on +X; a light pass's too, which has that light alone in its mask, the first pass
  // none): the object once more for each, where its first pass is (blended objects: by
  // their alpha, where they are seen): the diffuse texture times the material's colour lit by the
  // light alone (no ambient, sun or light map) times twice the cube at the point's lookup vector
  // (the light's m_TextureMatrix), alpha times the cube's, fogged towards black. The light: per
  // pixel as the object's other lights where bump mapping lights it per pixel (with its normal
  // map and specular), else per vertex as a point light of its radius, clamped to 1 (per pixel
  // with d3d12_PixelLighting, the light as per vertex). The terrain
  // under the light (eDC_TerrainLight): 0.75 * texture + 0.25 lit per pixel, falling off linearly to
  // the radius, added.
  const bool bTerrain = eDC == eDC_TerrainLight;
  if (bPathDraw || m_bSpritePass || m_bReflectionPass || !HasNormal(nFormat) ||
      (eDC != eDC_Opaque && eDC != eDC_AlphaTest && eDC != eDC_AlphaBlend && !bTerrain))
    return;
  const std::span<CDLight *const> Lights = m_pScene->GetLights();
  const bool bBlended = bItemBlended && !bTerrain;
  const bool bPixel = bTerrain || (CV_r_Quality_BumpMapping > 0 && Props.bPixelLighting && eLighting != ELighting::None);
  // d3d12_PixelLighting: the others per pixel too, the light as per vertex.
  const bool bVertexLights = !bPixel && CV_d3d12_PixelLighting;
  // (A light-mapped draw's DF_SPECULAR is its light map lamps', d3d12_LightmapSpecular: not the projector's, whose
  // highlight its pass sets below, d3d12_ProjectorSpecular.)
  const uint32 nKeep = bTerrain ? DF_TEXGEN_WORLD
                                : DF_TEXMATRIX | DF_ALPHATEST | DF_ALPHATEST_LESS | (bPixel ? DF_BUMP | ((dc.nFlags & DF_TEX1_LIGHTMAP) ? 0 : DF_SPECULAR) : 0);
  const uint32 nFlags = (dc.nFlags & nKeep) | DF_LIGHTING | (bPixel || bVertexLights ? DF_PIXEL_LIGHTING : 0) | (m_bFog ? DF_FOG : 0);
  const uint32 nFlags2 = bVertexLights ? DF2_VERTEX_LIGHTS | (pObj->m_pCharInstance ? 0 : DF2_SMOOTH_FALLOFF) : 0;
  Vec3 vCenter;
  float r;
  GetLightSphere(World, pLB, vCenter, r);
  for (size_t i = 0; i < Lights.size() && i < 32; i++)
  {
    const CDLight *pLight = Lights[i];
    if (!pLight || !(pLight->m_Flags & DLF_PROJECT) || !(pObj->m_DynLMMask & (1u << i)))
      continue;
    if ((pLight->m_Flags & (DLF_HEATSOURCE | DLF_LIGHTSOURCE)) == DLF_HEATSOURCE)
      continue;
    // d3d12_LightImages: the frame of the image's sequence the light casts now.
    CTexture *pCube = LightImageAt(*pLight, iTimer ? iTimer->GetCurrTime() : 0.0f, CV_d3d12_LightImages > 0);
    if (!pCube)
      continue;
    dc.nFlags = nFlags;
    dc.nFlags2 = DF2_NO_SUN | DF2_PROJECTOR | DF2_FOG_BLACK | (bTerrain ? DF2_TERRAIN_LIGHT : 0) | nFlags2;
    // The first pass has the reflection by rays (d3d12_RTPbrReflections): this one its metal's light as much less.
    if (dc.nPbr[2])
      dc.nPbr[3] |= XR_PBR_LIGHT_PASS;
    // d3d12_ProjectorSpecular: over a light map a specular bump template's pass of the projector has its highlight, as
    // the original's light-map shaders of those templates add it (Training's bunker's rusty plates under its lamp), with
    // the material's specular colour (times the texture's alpha for the gloss alpha ones).
    if (bPixel && !bTerrain && (nFlags & DF_PIXEL_LIGHTING) && !(nFlags & DF_SPECULAR) &&
        CV_d3d12_ProjectorSpecular && Props.bSpecular && it.pRes && it.pRes->m_LMaterial)
    {
      const CFColor &Spec = it.pRes->m_LMaterial->Front.m_Specular;
      dc.nFlags |= DF_SPECULAR;
      Set4(dc.vSpecular, Spec.r, Spec.g, Spec.b, Props.bGlossAlpha ? 1.0f : 0.0f);
    }
    if (pDiffuse)
    {
      dc.nFlags |= DF_TEX0;
      dc.nTex0 = pDiffuse->GetSRV();
      dc.nSamplers = bTerrain ? XR_SAMPLER_LINEAR_CLAMP : pDiffuse->GetSampler();
    }
    if (bTerrain)
      Set4(dc.vColor, 1, 1, 1, 1);
    else
      Set4(dc.vColor, MatColor.r * pObj->m_Color.r, MatColor.g * pObj->m_Color.g, MatColor.b * pObj->m_Color.b,
           bBlended && !it.bFade ? (Props.bNoOpacity ? 1.0f : GetOpacity(it.pRes)) * pObj->m_Color.a : 1.0f);
    Set4(dc.vAmbient, 0, 0, 0, bTerrain ? 1.0f : 2.0f);
    // Its rays (d3d12_RTLightShadows) end further short of it: its picture draws its fitting's shade.
    SetPointLight(dc, 0, pLight, pObj, vCenter, r, CV_d3d12_RTProjectorShadowGap);
    dc.nLights = 1;
    dc.nTex5 = pCube->GetSRV();
    memcpy(dc.mParams0, pLight->m_TextureMatrix.data, sizeof(dc.mParams0));
    Key.nState = bTerrain ? GS_BLSRC_ONE | GS_BLDST_ONE
                 : bBlended ? GS_BLSRC_SRCALPHA | GS_BLDST_ONE
                            : GS_BLSRC_ONE | GS_BLDST_ONE | GS_DEPTHFUNC_EQUAL;
    if (m_bUnderDrawn && it.eList == eRL_Blended)
      SetUnderwaterFog(dc, Key.nState);
    TexCoord1.reset();
    // (r_Parallax: its texture offset as the first pass's, with the tangent frames.)
    if (!(dc.nFlags & DF_BUMP) && !dc.nParallax[0])
      Tangents.reset();
    pTex = pDiffuse;
    Draw();
  }
}

void CD3D12Renderer::DumpItem(int nIndex, const SRenderItem &it, int eList)
{
  static const char *const s_DrawClasses[] = { "NoDraw", "Opaque", "AlphaTest", "AlphaTestVColor", "VColor", "AlphaBlend", "Additive", "Terrain", "Sky", "Engine", "Water", "WaterBottom", "WaterBeach", "TerrainLayer", "Decal",
                                                "TerrainShadow", "Caustics", "FogLayer", "ScopeLens", "Flare", "Modulate", "TerrainLight", "ShadowOnly",
                                                "ProcFlare", "ScreenTex", "ScreenBump", "Mirror", "HeatHaze", "ShaderFx", "ShaderFxBlend" };
  const CCObject *pObj = it.pObj;
  const char *szLB = "";
  if (it.pRE->m_Type == eDATA_OcLeaf && static_cast<CREOcLeaf *>(it.pRE)->m_pBuffer)
    szLB = static_cast<CREOcLeaf *>(it.pRE)->m_pBuffer->m_sSource;
  const CTexture *pTex = GetDiffuseTexture(it.pRes);
  fprintf(m_pFrameDump.get(), "[%d] list %d sort 0x%x fog %d %s RE %d shader '%s' templ '%s' tex '%s' lb '%s' pos (%.2f %.2f %.2f) flags 0x%x LM %d (dir %d occl %d HDR %d) LMTC %d mask 0x%x amb (%.2f %.2f %.2f) col (%.2f %.2f %.2f %.2f) res aref %.3f opacity %.2f flags 0x%x casters %d dist %.2f (by the object %.2f) sortid %g\n",
          nIndex, eList, it.nSort, it.nFog, (unsigned)it.eDrawClass < std::size(s_DrawClasses) ? s_DrawClasses[it.eDrawClass] : "?", it.pRE->m_Type,
          it.pShader ? it.pShader->GetName() : "", it.pShader ? it.pShader->GetProps().Template.c_str() : "", pTex ? pTex->m_Name.c_str() : "",
          szLB ? szLB : "",
          pObj->m_Matrix.data[12], pObj->m_Matrix.data[13], pObj->m_Matrix.data[14], pObj->m_ObjFlags, pObj->m_nLMId,
          pObj->m_nLMDirId, pObj->m_nOcclId, pObj->m_nHDRLMId, pObj->m_pLMTCBufferO ? 1 : 0, pObj->m_DynLMMask, pObj->m_AmbColor.x, pObj->m_AmbColor.y, pObj->m_AmbColor.z,
          pObj->m_Color.r, pObj->m_Color.g, pObj->m_Color.b, pObj->m_Color.a, it.pRes ? it.pRes->m_AlphaRef : 0.0f,
          it.pRes ? it.pRes->m_Opacity : 1.0f, it.pRes ? it.pRes->m_ResFlags : 0,
          pObj->m_pShadowCasters ? reinterpret_cast<const int *>(pObj->m_pShadowCasters)[2] : -1, it.fDistance, it.fObjectDistance,
          pObj->m_SortId);
  if (it.bBakedLightCopy)
    fprintf(m_pFrameDump.get(), "    not drawn: a light mapped surface again for a light its light map has\n");
  if (it.bFade)
    fprintf(m_pFrameDump.get(), "    fading in or out by its distance: blended by its alpha %.3f (d3d12_FadeBlend)\n", FadeAlpha(pObj));
  if (pTex && (pTex->m_pPbrM || pTex->m_pPbrN))
    fprintf(m_pFrameDump.get(), "    RayMaster maps: material '%s'%s normals '%s' depth share %.2f\n",
            pTex->m_pPbrM ? pTex->m_pPbrM->m_Name.c_str() : "", pTex->m_pPbrM && pTex->m_pPbrM->m_bFlatHeight ? " (its height flat)" : "",
            pTex->m_pPbrN ? pTex->m_pPbrN->m_Name.c_str() : "", pTex->m_fParallaxShare);
  if (pTex && pTex->m_bSkin)
    fprintf(m_pFrameDump.get(), "    skin (r_Skin %d): lit as skin where lit per pixel\n", CV_r_Skin);
  if (pTex && pTex->m_bUpscaled)
    fprintf(m_pFrameDump.get(), "    upscaled (r_TexUpscaled): %d x %d, its file's own %d x %d\n", pTex->m_nWidth, pTex->m_nHeight,
            pTex->m_nOrigWidth, pTex->m_nOrigHeight);
  // The rotation and scale of the object's matrix, when it has one.
  const float *m = pObj->m_Matrix.data;
  if (m[0] != 1 || m[1] != 0 || m[2] != 0 || m[4] != 0 || m[5] != 1 || m[6] != 0 || m[8] != 0 || m[9] != 0 || m[10] != 1)
    fprintf(m_pFrameDump.get(), "    matrix x (%.3f %.3f %.3f) y (%.3f %.3f %.3f) z (%.3f %.3f %.3f)\n", m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]);

  // Shader parameters of the object and the resources, the element's custom data.
  auto Params = [](const TArray<SShaderParam> *pParams)
  {
    std::string s;
    for (int i = 0; pParams && i < pParams->Num(); i++)
    {
      const SShaderParam &p = (*pParams)[i];
      char sz[128];
      switch (p.m_Type)
      {
      case eType_FLOAT:  snprintf(sz, sizeof(sz), " %s=%g", p.m_Name, p.m_Value.m_Float); break;
      case eType_STRING: snprintf(sz, sizeof(sz), " %s='%s'", p.m_Name, p.m_Value.m_String ? p.m_Value.m_String : ""); break;
      case eType_FCOLOR: snprintf(sz, sizeof(sz), " %s=(%g %g %g %g)", p.m_Name, p.m_Value.m_Color[0], p.m_Value.m_Color[1], p.m_Value.m_Color[2], p.m_Value.m_Color[3]); break;
      case eType_VECTOR: snprintf(sz, sizeof(sz), " %s=(%g %g %g)", p.m_Name, p.m_Value.m_Vector[0], p.m_Value.m_Vector[1], p.m_Value.m_Vector[2]); break;
      default:           snprintf(sz, sizeof(sz), " %s=%d", p.m_Name, p.m_Value.m_Int); break;
      }
      s += sz;
    }
    return s;
  };
  const std::string ObjParams = Params(pObj->m_ShaderParams), ResParams = Params(it.pRes ? &it.pRes->m_ShaderParams : nullptr);
  const CREOcLeaf *pLeaf = it.pRE->m_Type == eDATA_OcLeaf ? static_cast<const CREOcLeaf *>(it.pRE) : nullptr;
  if (!ObjParams.empty() || !ResParams.empty() || (pLeaf && pLeaf->m_CustomData))
  {
    fprintf(m_pFrameDump.get(), "    params: object {%s } resources {%s }", ObjParams.c_str(), ResParams.c_str());
    if (pLeaf && pLeaf->m_CustomData)
    {
      fprintf(m_pFrameDump.get(), " custom data %d:", pLeaf->m_nCountCustomData);
      for (int i = 0; i < std::min(pLeaf->m_nCountCustomData, 4) * 4; i++)
        fprintf(m_pFrameDump.get(), " %g", ((const float *)pLeaf->m_CustomData)[i]);
    }
    fprintf(m_pFrameDump.get(), "\n");
  }

  // The material's other texture slots by name, '*' when loaded.
  if (it.pRes)
  {
    std::string Slots;
    for (int i = 0; i < EFTT_MAX; i++)
    {
      const SEfResTexture *pT = it.pRes->m_Textures[i];
      if (i == EFTT_DIFFUSE || !pT || pT->m_Name.empty())
        continue;
      char sz[300];
      snprintf(sz, sizeof(sz), " %d '%s'%s", i, pT->m_Name.c_str(), pT->m_TU.m_ITexPic ? "*" : "");
      Slots += sz;
    }
    if (!Slots.empty())
      fprintf(m_pFrameDump.get(), "    texture slots:%s\n", Slots.c_str());
  }

  // The sky: its values, and how many fog layers and portals (areas open to the sky) it has.
  if (it.pRE->m_Type == eDATA_Sky)
  {
    const CRESky *pSky = static_cast<const CRESky *>(it.pRE);
    int nPortals = 0;
    for (const auto &Portal : pSky->m_arrvPortalVerts)
      nPortals += Portal[0].xyz != Portal[1].xyz ? 1 : 0;
    fprintf(m_pFrameDump.get(), "    sky: water level %.2f stretching %.2f alpha %.2f sphere list %d fog layers %d %d portals %d\n", pSky->m_fTerrainWaterLevel,
            pSky->m_fSkyBoxStretching, pSky->m_fAlpha, pSky->m_nSphereListId, pSky->m_parrFogLayer ? pSky->m_parrFogLayer->Count() : -1,
            pSky->m_parrFogLayer2 ? pSky->m_parrFogLayer2->Count() : -1, nPortals);
    const float *m = pObj->m_Matrix.data;
    fprintf(m_pFrameDump.get(), "    sky matrix: (%.4f %.4f %.4f) (%.4f %.4f %.4f) (%.4f %.4f %.4f)\n", m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9],
            m[10]);
  }

  // The tangent frames of the video copy (bump mapping): how many, of how many vertices.
  if (pLeaf && pLeaf->m_pBuffer)
  {
    const CVertexBuffer *pVB = pLeaf->m_pBuffer->GetVertexContainer()->m_pVertexBuffer;
    if (pVB && pVB->m_VS[VSF_TANGENTS].m_VData)
      fprintf(m_pFrameDump.get(), "    tangents: %d of %d vertices\n", pVB->m_VS[VSF_TANGENTS].m_nItems, pVB->m_NumVerts);
  }

  // Terrain sectors: the element's custom texture binds and the texture coordinates in its custom
  // data (the sector's, then those of the cliff textures in binds 1 and 2).
  if (pLeaf && it.eDrawClass == eDC_Terrain && szLB && !strcmp(szLB, "TerrainSector"))
  {
    FILE *f = m_pFrameDump.get();
    fprintf(f, "    texture binds");
    for (int b : pLeaf->m_CustomTexBind)
    {
      const CTexture *pB = b > 0 && m_pTextures ? m_pTextures->GetByID(b) : nullptr;
      fprintf(f, " %d '%s'", b, pB ? pB->m_Name.c_str() : "");
    }
    if (const float *pCustom = (const float *)pLeaf->m_CustomData)
    {
      fprintf(f, ", custom data");
      const int nBinds = pLeaf->m_CustomTexBind[2] > 0 ? 2 : pLeaf->m_CustomTexBind[1] > 0 ? 1 : 0;
      for (int i = 0; i < 4 + 8 * nBinds; i++)
        fprintf(f, " %g", pCustom[i]);
    }
    fprintf(f, "\n");
  }

  // Light mapped elements: the chunk's vertices and indices, the object's light map texture
  // coordinates (count, those of the chunk's first vertex).
  if (pObj->m_nLMId > 0 && m_pTextures)
  {
    const CTexture *pLM = m_pTextures->GetByID(pObj->m_nLMId), *pDir = pObj->m_nLMDirId > 0 ? m_pTextures->GetByID(pObj->m_nLMDirId) : nullptr;
    fprintf(m_pFrameDump.get(), "    light map '%s' %dx%d, direction '%s'\n", pLM ? pLM->m_Name.c_str() : "?", pLM ? pLM->m_nWidth : 0, pLM ? pLM->m_nHeight : 0,
            pDir ? pDir->m_Name.c_str() : "");
  }
  if (pLeaf && pLeaf->m_pChunk && pObj->m_pLMTCBufferO)
  {
    const CMatInfo *pC = pLeaf->m_pChunk;
    const CVertexBuffer *pVB = pObj->m_pLMTCBufferO->m_pVertexBuffer;
    const CLeafBuffer *pVC = pLeaf->m_pBuffer ? pLeaf->m_pBuffer->GetVertexContainer() : nullptr;
    FILE *f = m_pFrameDump.get();
    fprintf(f, "    chunk: vertices %d + %d of %d, indices %d + %d; light map coordinates %d", pC->nFirstVertId, pC->nNumVerts,
            pVC && pVC->m_pSecVertBuffer ? pVC->m_pSecVertBuffer->m_NumVerts : 0, pC->nFirstIndexId, pC->nNumIndices, pVB ? pVB->m_NumVerts : 0);
    if (pVB && pVB->m_VS[VSF_GENERAL].m_VData && pC->nFirstVertId >= 0 && pC->nFirstVertId < pVB->m_NumVerts)
    {
      const float *uv = (const float *)pVB->m_VS[VSF_GENERAL].m_VData + 2 * (size_t)pC->nFirstVertId;
      fprintf(f, ", first (%g %g)", uv[0], uv[1]);
      // Where the chunk's light lies in the map: the box of its coordinates.
      float vMin[2] = { uv[0], uv[1] }, vMax[2] = { uv[0], uv[1] };
      for (int i = 1; i < pC->nNumVerts && pC->nFirstVertId + i < pVB->m_NumVerts; i++)
        for (int c = 0; c < 2; c++)
        {
          vMin[c] = std::min(vMin[c], uv[2 * i + c]);
          vMax[c] = std::max(vMax[c], uv[2 * i + c]);
        }
      fprintf(f, ", box (%g %g) to (%g %g)", vMin[0], vMin[1], vMax[0], vMax[1]);
    }
    fprintf(f, "\n");
  }

  // Water elements: the object's matrix and the first vertices, word by word (float and hex).
  if (pLeaf && pLeaf->m_pBuffer && (it.eDrawClass == eDC_Water || it.eDrawClass == eDC_WaterBottom || it.eDrawClass == eDC_WaterBeach))
  {
    const CLeafBuffer *pVC = pLeaf->m_pBuffer->GetVertexContainer();
    const CVertexBuffer *pVB = pVC->m_pSecVertBuffer && pVC->m_pSecVertBuffer->m_VS[VSF_GENERAL].m_VData ? pVC->m_pSecVertBuffer : pVC->m_pVertexBuffer;
    FILE *f = m_pFrameDump.get();
    fprintf(f, "    matrix");
    for (float v : pObj->m_Matrix.data)
      fprintf(f, " %g", v);
    if (pLeaf->m_pChunk)
      fprintf(f, " chunk: vertices %d + %d, indices %d + %d", pLeaf->m_pChunk->nFirstVertId, pLeaf->m_pChunk->nNumVerts,
              pLeaf->m_pChunk->nFirstIndexId, pLeaf->m_pChunk->nNumIndices);
    fprintf(f, "\n");
    if (pVB && pVB->m_VS[VSF_GENERAL].m_VData)
    {
      const int nStride = CD3D12Pipeline::GetVertexSize(pVB->m_vertexformat);
      fprintf(f, "    vertices: format %d, %d of them\n", pVB->m_vertexformat, pVB->m_NumVerts);
      for (int i = 0; i < std::min(pVB->m_NumVerts, 8) && nStride > 0; i++)
      {
        const uint32 *w = (const uint32 *)((const byte *)pVB->m_VS[VSF_GENERAL].m_VData + (size_t)i * nStride);
        fprintf(f, "     ");
        for (int k = 0; k < nStride / 4; k++)
          fprintf(f, " %g/%08x", std::bit_cast<float>(w[k]), w[k]);
        fprintf(f, "\n");
      }
    }
  }
}

void CD3D12Renderer::DumpDraw(const SDrawConstants &dc, const SPipelineKey &Key, const CTexture *pTex)
{
  static const char *const s_Flags[] = { "TEX0", "TEX1", "VCOLOR", "VCOLOR_X2", "LIGHTING", "ALPHATEST", "TEXGEN_WORLD", "TEXMATRIX", "FOG",
                                         "TEX1_DETAIL", "TEX1_LIGHTMAP", "ALPHA_FROM_TEX", "CUBE0", "TEX0_ALPHA_ONLY", "SCREEN_POS", "ALPHATEST_LESS", "TEXGEN1_WORLD",
                                         "ALPHA_ONE", "TEX0_ARRAY", "DETAIL_LAYER", "TERRAIN_CLIFF", "DETAIL_BUMP", "DECAL_FADE", "SHADOWS",
                                         "SHADOW_PASS", "SHADOW_DEBUG", "LIGHTMAP_DIR", "VALPHA_ONLY", "CAUSTICS", "BUMP", "PIXEL_LIGHTING", "SPECULAR" };
  std::string Flags;
  for (size_t i = 0; i < std::size(s_Flags); i++)
    if (dc.nFlags & (1u << i))
      Flags += (Flags.empty() ? "" : "|") + std::string(s_Flags[i]);
  FILE *f = m_pFrameDump.get();
  if (dc.nFlags2 & DF2_ADD_TEX4)
    Flags += (Flags.empty() ? "" : "|") + std::string("ADD_TEX4");
  if (dc.nFlags2 & DF2_GLASS)
    Flags += (Flags.empty() ? "" : "|") + std::string("GLASS");
  if (dc.nFlags2 & DF2_PROJECTOR)
    Flags += (Flags.empty() ? "" : "|") + std::string("PROJECTOR");
  if (dc.nFlags2 & DF2_TERRAIN_LIGHT)
    Flags += (Flags.empty() ? "" : "|") + std::string("TERRAIN_LIGHT");
  if (dc.nFlags2 & DF2_NO_SUN)
    Flags += (Flags.empty() ? "" : "|") + std::string("NO_SUN");
  if (dc.nFlags2 & DF2_VERTEX_LIGHTS)
    Flags += (Flags.empty() ? "" : "|") + std::string("VERTEX_LIGHTS");
  if (dc.nFlags2 & DF2_SMOOTH_FALLOFF)
    Flags += (Flags.empty() ? "" : "|") + std::string("SMOOTH_FALLOFF");
  if (dc.nFlags2 & DF2_LIGHTMAP_LIGHTS)
    Flags += (Flags.empty() ? "" : "|") + std::string("LIGHTMAP_LIGHTS");
  if (dc.nFlags2 & DF2_AO_BAKED)
    Flags += (Flags.empty() ? "" : "|") + std::string("AO_BAKED");
  if (dc.nFlags2 & DF2_AO_ALL)
    Flags += (Flags.empty() ? "" : "|") + std::string("AO_ALL");
  fprintf(f, "    draw: fmt %d state 0x%x cull %d bias %d flags %s tex0 '%s' alpharef %.3f col (%.2f %.2f %.2f %.2f) amb (%.2f %.2f %.2f) x%g lights %u",
          Key.nVertexFormat, Key.nState, Key.nCull, Key.bDepthBias, Flags.c_str(), (dc.nFlags & DF_TEX0) && pTex ? pTex->m_Name.c_str() : "",
          dc.fAlphaRef, dc.vColor[0], dc.vColor[1], dc.vColor[2], dc.vColor[3], dc.vAmbient[0], dc.vAmbient[1], dc.vAmbient[2], dc.vAmbient[3], dc.nLights);
  if (dc.nFlags & DF_SHADOWS)
    fprintf(f, " shadow maps %d", (int)dc.vShadowParams[0]);
  if (dc.nFlags & DF_TEXGEN_WORLD)
    fprintf(f, " texgen u (%g %g %g %g) v (%g %g %g %g)", dc.vTexGenU[0], dc.vTexGenU[1], dc.vTexGenU[2], dc.vTexGenU[3], dc.vTexGenV[0],
            dc.vTexGenV[1], dc.vTexGenV[2], dc.vTexGenV[3]);
  if (dc.nParallax[0])
    fprintf(f, " parallax (r_Parallax) depth %.4f filter %u", dc.vParallax[0], dc.nParallax[3]);
  if ((dc.nFlags & DF_BUMP) && pTex && pTex->m_pPbrN && dc.nTex3 == (uint32)pTex->m_pPbrN->GetSRV())
    fprintf(f, " normals (r_PbrNormals)");
  if (dc.nPathDecal[0])
    fprintf(f, " paths' light of the surface under it (d3d12_PTDecalLight)");
  if (dc.vSkin[0] > 0)
    fprintf(f, " skin (r_Skin) roughness %.2f to %.2f scatter %.2f", dc.vSkin[1], dc.vSkin[2], dc.vSkin[3]);
  if (dc.nPbr[0] && (dc.nFlags & DF_SPECULAR))
    fprintf(f, " roughness (r_PbrRoughness) %s specular (%.2f %.2f %.2f) gloss %s",
            pTex && pTex->m_pPbrR && dc.nPbr[0] == (uint32)pTex->m_pPbrR->GetSRV() ? "map" : "material map", dc.vSpecular[0], dc.vSpecular[1],
            dc.vSpecular[2], dc.vSpecular[3] > 0 ? "alpha" : "1");
  if (dc.nPbr[2] && pTex)
  {
    const bool bLight = (dc.nPbr[3] & XR_PBR_LIGHT_PASS) != 0;
    fprintf(f, " reflection (d3d12_RTPbrReflections)%s roughness %.2f metal %.2f%s%s", bLight ? " light pass" : "", PbrMeanRoughness(*pTex),
            pTex->m_pPbrM ? pTex->m_pPbrM->m_vPbrMean[1] : 0.0f,
            !bLight && CV_d3d12_RTPbrScreen && m_nReflCopyFrame == m_nFrames - 1 ? " screen (d3d12_RTPbrScreen)" : "",
            !bLight && CV_d3d12_RTPbrQuad ? " quad (d3d12_RTPbrQuad)" : "");
    if (!bLight && CV_r_PbrAO)
      fprintf(f, " occlusion (r_PbrAO) %.2f", pTex->m_pPbrM ? pTex->m_pPbrM->m_vPbrMean[2] : 1.0f);
  }
  for (uint32 i = 0; i < dc.nLights; i++)
    fprintf(f, " {(%.1f %.1f %.1f %.0f) col (%.2f %.2f %.2f) att (%.3f %.3f %.1f) 1/r %.4f}", dc.vLightPos[i][0], dc.vLightPos[i][1], dc.vLightPos[i][2],
            dc.vLightPos[i][3], dc.vLightColor[i][0], dc.vLightColor[i][1], dc.vLightColor[i][2], dc.vLightAtten[i][0], dc.vLightAtten[i][1], dc.vLightAtten[i][2],
            dc.vLightAtten[i][3]);
  fprintf(f, "\n");
}

void CD3D12Renderer::SetObjectLights(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB)
{
  // The lights of the object's m_DynLMMask besides the sun (an empty mask: none, and no sun), at most
  // XR_MAX_DRAW_LIGHTS; projected lights are not among them (their pass is of its own, DrawLeafItem).
  // Point lights: SetPointLight. Directional lights come from their origin.
  Vec3 vCenter;
  float r;
  GetLightSphere(World, pLB, vCenter, r);
  const std::span<CDLight *const> Lights = m_pScene->GetLights();
  // The sun lights the object only with its bit in the mask: the engine leaves it out where the sun
  // does not reach (the first person weapon in a tunnel).
  const CDLight *pSun = m_pScene->GetSun();
  for (size_t i = 0; pSun && i < Lights.size() && i < 32; i++)
  {
    if (Lights[i] == pSun && !(pObj->m_DynLMMask & (1u << i)))
      dc.nFlags2 |= DF2_NO_SUN;
  }
  uint32 n = 0;
  for (size_t i = 0; i < Lights.size() && i < 32 && n < XR_MAX_DRAW_LIGHTS; i++)
  {
    const CDLight *pLight = Lights[i];
    if (!pLight || (pLight->m_Flags & (DLF_SUN | DLF_PROJECT)))
      continue;
    // A heat source alone gives no light (heat vision, ItemHeat).
    if ((pLight->m_Flags & (DLF_HEATSOURCE | DLF_LIGHTSOURCE)) == DLF_HEATSOURCE)
      continue;
    // A light baked into light maps (DLF_LM) lights an object with a light map through it only.
    if ((pLight->m_Flags & DLF_LM) && pObj->m_nLMId > 0)
      continue;
    if ((pObj->m_DynLMMask & (1u << i)) == 0)
      continue;
    if (pLight->m_Flags & DLF_DIRECTIONAL)
    {
      Vec3 vDir = pLight->m_Origin - vCenter;
      const float fLen = vDir.GetLength();
      vDir = fLen > 0 ? vDir / fLen : Vec3(0, 0, 1);
      Set4(dc.vLightColor[n], pLight->m_Color.r, pLight->m_Color.g, pLight->m_Color.b, 1);
      Set4(dc.vLightSpec[n], pLight->m_SpecColor.r, pLight->m_SpecColor.g, pLight->m_SpecColor.b, 1);
      Set4(dc.vLightPos[n], vDir.x, vDir.y, vDir.z, 2);
      Set4(dc.vLightAtten[n], 1, 0, 0, 0);
      n++;
      continue;
    }
    SetPointLight(dc, n++, pLight, pObj, vCenter, r);
  }
  dc.nLights = n;
}

bool CD3D12Renderer::AddLightmapLamps(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB)
{
  // The lamps baked into the object's light map (DLF_LM, not the sun nor a projector) of its m_DynLMMask after the
  // draw's lights (XR_LIGHT_LIGHTMAP_LAMP: General.hlsl takes their highlights alone, no light and no ray), while there
  // is room. With none of the draw's own lights the light map's draw takes the lights' path (DF2_LIGHTMAP_LIGHTS), which
  // with these alone gives the light of its vAmbient as before.
  const std::span<CDLight *const> Lights = m_pScene->GetLights();
  Vec3 vCenter;
  float r;
  GetLightSphere(World, pLB, vCenter, r);
  const uint32 nBefore = (dc.nFlags2 & DF2_LIGHTMAP_LIGHTS) ? dc.nLights : 0;
  uint32 n = nBefore;
  // Which lamps reach it: by its box where it stands, turned and scaled (vCenter and r are the original's, neither).
  Vec3 vReach = vCenter;
  float fReach = r;
  const CLeafBuffer *pVC = pLB->GetVertexContainer();
  if (pVC->m_vBoxMin.x <= pVC->m_vBoxMax.x)
  {
    const float *m = World.data;
    const Vec3 c = (pVC->m_vBoxMin + pVC->m_vBoxMax) * 0.5f;
    vReach = Vec3(c.x * m[0] + c.y * m[4] + c.z * m[8] + m[12], c.x * m[1] + c.y * m[5] + c.z * m[9] + m[13],
                  c.x * m[2] + c.y * m[6] + c.z * m[10] + m[14]);
    fReach = r * std::max({ Vec3(m[0], m[1], m[2]).GetLength(), Vec3(m[4], m[5], m[6]).GetLength(), Vec3(m[8], m[9], m[10]).GetLength() });
  }
  for (size_t i = 0; i < Lights.size() && i < 32 && n < XR_MAX_DRAW_LIGHTS; i++)
  {
    const CDLight *pLight = Lights[i];
    if (!pLight || !(pLight->m_Flags & DLF_LM) || (pLight->m_Flags & (DLF_SUN | DLF_PROJECT | DLF_DIRECTIONAL)) ||
        (pLight->m_Flags & (DLF_HEATSOURCE | DLF_LIGHTSOURCE)) == DLF_HEATSOURCE || !(pObj->m_DynLMMask & (1u << i)))
      continue;
    // Not where it cannot reach (its sphere off the object's).
    if ((pLight->m_Origin - vReach).GetLength() > pLight->m_fRadius + fReach)
      continue;
    SetPointLight(dc, n, pLight, pObj, vCenter, r);
    dc.vLightPos[n][3] = XR_LIGHT_LIGHTMAP_LAMP;
    Set4(dc.vLightColor[n], 0, 0, 0, 0);
    n++;
  }
  if (n == nBefore)
    return false;
  dc.nLights = n;
  dc.nFlags2 |= DF2_LIGHTMAP_LIGHTS | DF2_VERTEX_LIGHTS | DF2_SMOOTH_FALLOFF;
  return true;
}

void CD3D12Renderer::SetPathFillLights(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB)
{
  // The fill lights of a lit object (DLF_AMBIENT_LIGHT, directional: the characters' light from above, the light maps'
  // stand-in) as the G-buffer draw's lights, which General.hlsl (XR_PT) adds to the game's ambient light on it that the
  // paths fill in with, as the raster lights it with them (no shadow: a cave's roof does not hide it); with
  // d3d12_PTFillLights they light the scene as the path tracer's lamps instead (UpdatePathLights).
  dc.nLights = 0;
  if (CV_d3d12_PTFillLights)
    return;
  Vec3 vCenter;
  float r;
  GetLightSphere(World, pLB, vCenter, r);
  const std::span<CDLight *const> Lights = m_pScene->GetLights();
  uint32 n = 0;
  for (size_t i = 0; i < Lights.size() && i < 32 && n < XR_MAX_DRAW_LIGHTS; i++)
  {
    const CDLight *pLight = Lights[i];
    if (!pLight || (pLight->m_Flags & (DLF_AMBIENT_LIGHT | DLF_DIRECTIONAL | DLF_SUN | DLF_PROJECT)) != (DLF_AMBIENT_LIGHT | DLF_DIRECTIONAL) ||
        !(pObj->m_DynLMMask & (1u << i)))
      continue;
    Vec3 vDir = pLight->m_Origin - vCenter;
    const float fLen = vDir.GetLength();
    vDir = fLen > 0 ? vDir / fLen : Vec3(0, 0, 1);
    Set4(dc.vLightColor[n], pLight->m_Color.r, pLight->m_Color.g, pLight->m_Color.b, 1);
    Set4(dc.vLightSpec[n], 0, 0, 0, 0);
    Set4(dc.vLightPos[n], vDir.x, vDir.y, vDir.z, 2);
    Set4(dc.vLightAtten[n], 1, 0, 0, 0);
    n++;
  }
  dc.nLights = n;
}

CTexture *CD3D12Renderer::GetDetailTexture()
{
  if (!m_pTextures)
    return nullptr;
  if (!m_pDetailTexture)
    m_pDetailTexture = m_pTextures->LoadTexture("textures/terrain/detail/default", 0, 0, eTT_Base, -1, -1, -1, 0);
  return m_pDetailTexture && m_pDetailTexture->IsTextureLoaded() ? m_pDetailTexture : nullptr;
}

CTexture *CD3D12Renderer::GetNormalMap(SRenderShaderResources *pRes)
{
  return pRes && m_pShaders ? m_pShaders->LoadNormalMap(pRes) : nullptr;
}

CTexture *CD3D12Renderer::GetGlowMap(SRenderShaderResources *pRes)
{
  if (!pRes || !m_pShaders)
    return nullptr;
  CTexture *pMap = m_pShaders->LoadResourceTexture(pRes, EFTT_GLOSS);
  return pMap && !pMap->IsCube() && !(pMap->GetFlags() & FT_NOTFOUND) && pMap->IsTextureLoaded() ? pMap : nullptr;
}

CTexture *CD3D12Renderer::GetEnvCubeMap(SRenderShaderResources *pRes)
{
  if (!m_pShaders || !m_pTextures)
    return nullptr;
  // The material's cube is EFTT_CUBEMAP, the name of a face; EFTT_REFLECTION is not used.
  CTexture *pCube = pRes ? m_pShaders->LoadResourceTexture(pRes, EFTT_CUBEMAP) : nullptr;
  if (pCube && pCube->IsCube() && pCube->IsTextureLoaded())
    return pCube;
  if (!m_pDefaultCube)
    m_pDefaultCube = m_pTextures->LoadTexture("textures/defaults/defaultcm", 0, 0, eTT_Cubemap, -1, -1, -1, 0);
  return m_pDefaultCube && m_pDefaultCube->IsCube() && m_pDefaultCube->IsTextureLoaded() ? m_pDefaultCube : nullptr;
}

void CD3D12Renderer::DrawSkyItem(const SRenderItem &it)
{
  if (it.eDrawClass != eDC_Sky || !m_pShaders || !m_pTextures)
    return;
  const SSkyShader *pSkyShader = m_pShaders->FindSky(it.pShader->GetName());
  if (!pSkyShader)
    return;
  auto Box = std::find_if(m_SkyBoxes.begin(), m_SkyBoxes.end(), [&](const SSkyBoxTextures &b) { return b.Name == it.pShader->GetName(); });
  if (Box == m_SkyBoxes.end())
  {
    SSkyBoxTextures New;
    New.Name = it.pShader->GetName();
    static const char *const s_Suffixes[3] = { "_5", "_12", "_34" };
    // r_TexUpscaledSky 0: the game's own pictures (uncompressed), not the upscaled ones (BC1: the smooth gradients in steps).
    const bool bOwn = CV_r_TexUpscaledSky <= 0;
    if (bOwn)
      m_pTextures->SetKeepOwnPictures(true);
    for (int i = 0; i < 3; i++)
      New.pTex[i] = m_pTextures->LoadTexture(("textures/" + pSkyShader->Box + s_Suffixes[i]).c_str(), FT_CLAMP | FT_NOMIPS, 0, eTT_Base, -1, -1, -1, 0);
    for (const SSkyLayer &Layer : pSkyShader->Layers)
      New.Layers.push_back(m_pTextures->LoadTexture(Layer.Map.c_str(), FT_NOMIPS, 0, eTT_Base, -1, -1, -1, 0));
    if (bOwn)
      m_pTextures->SetKeepOwnPictures(false);
    m_SkyBoxes.push_back(std::move(New));
    Box = m_SkyBoxes.end() - 1;
  }
  m_nSceneSkyBox = (int)(Box - m_SkyBoxes.begin());

  // A box around the camera, of half size 32 in world axes: the top at z = 32 with u = (32 - y) / 64,
  // v = (x + 32) / 64, and the four sides from z = 32 down to z1 and on to z2. Seen from inside, the
  // sides make one picture from left to right: x = 32 (the upper half of _12), y = -32 (its lower
  // half, upside down), x = -32 (the upper half of _34), y = 32 (its lower half); along each side u
  // runs from 1 to 0 counter-clockwise (seen from above), and v from 0 (upper half) or 1 (lower
  // half) at the top to 0.5 at z1, which it keeps down to z2. With h the camera's height over the
  // water level, s the sky box stretching and F the far plane, z1 = -s h (30.72 / F + 1 / 128) and
  // z2 = -8 + h (30.72 / F - 0.018); both 0 below the water.
  const CRESky *pSky = static_cast<const CRESky *>(it.pRE);
  const float F = std::max(m_Camera.GetZMax(), 1.0f);
  const float h = m_Camera.GetPos().z - pSky->m_fTerrainWaterLevel;
  float z1 = 0, z2 = 0;
  if (h >= 0)
  {
    z1 = -pSky->m_fSkyBoxStretching * h * (30.72f / F + 1.0f / 128);
    z2 = -8 + h * (30.72f / F - 0.018f);
  }
  struct SSide
  {
    float x0, y0, x1, y1;   //!< from (u 1) to (u 0)
    float vTop;
    int nTex;
  };
  static const SSide s_Sides[4] =
  {
    {  32, -32,  32,  32, 0, 1 },
    { -32, -32,  32, -32, 1, 1 },
    { -32,  32, -32, -32, 0, 2 },
    {  32,  32, -32,  32, 1, 2 },
  };

  // The level's sky box angle (SkyBoxAngle of the mission) is the object's rotation about z (its
  // matrix, row vectors: x goes to its first row). The box above and the layers below are laid out as
  // the rotation of 90 degrees turns them (x to -y, y to x: Training's and Carrier's angle), so they
  // are turned by that one undone and the object's: Turn = R(90)^T R(object), rows (r1, -r0, r2) of
  // the object's matrix; the identity at 90 degrees.
  const float *m = it.pObj->m_Matrix.data;
  Matrix44 Turn;
  Turn.SetIdentity();
  for (int j = 0; j < 3; j++)
  {
    Turn.data[0 + j] = m[4 + j];
    Turn.data[4 + j] = -m[0 + j];
    Turn.data[8 + j] = m[8 + j];
  }
  // At 90 degrees (the float's cos 90 is not 0) exactly the identity: those levels' frames as before.
  if (std::abs(Turn.data[0] - 1) < 1e-5f && std::abs(Turn.data[1]) < 1e-5f)
    Turn.SetIdentity();
  m_fSceneSkyTurn[0] = Turn.data[0];
  m_fSceneSkyTurn[1] = Turn.data[1];

  // The view without its translation; no depth test or writes, no fog; texture * (1, 1, 1, alpha),
  // blended below alpha 1.
  Matrix44 View = m_CameraView;
  View.data[12] = View.data[13] = View.data[14] = 0;
  const Matrix44 ViewProj = Turn * View * m_SkyProjMatrix;
  const Matrix44 PrevViewProj = Turn * m_PrevSkyViewProj;
  const float fAlpha = std::clamp(pSky->m_fAlpha, 0.0f, 1.0f);
  m_fSceneSkyZ1 = z1;
  m_fSceneSkyAlpha = fAlpha;
  SPipelineKey Key = {};
  Key.nState = GS_NODEPTHTEST | (fAlpha < 1 ? GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA : 0);
  Key.nProgram = eD3D12P_General;
  Key.nCull = R_CULL_NONE;
  m_fDepthMin = 0;
  m_fDepthMax = 1;
  m_bItemScissor = false;
  // With r_HDRRendering the sky brighter towards the sun (d3d12_HDRSky), the box and its layers.
  const bool bSkyGlow = HdrSkyGlow() != 1;

  auto Draw = [&](int nTex, const struct_VERTEX_FORMAT_P3F_TEX2F *pVerts, int nVerts)
  {
    CTexture *pTex = Box->pTex[nTex];
    if (!pTex || !pTex->IsTextureLoaded() || pTex->IsCube())
      return;
    SDrawConstants dc = DefaultDrawConstants();
    memcpy(dc.mWorldViewProj, ViewProj.data, sizeof(dc.mWorldViewProj));
    if (m_bUpscaling)
      memcpy(dc.mPrevWorldViewProj, PrevViewProj.data, sizeof(dc.mPrevWorldViewProj));
    dc.nFlags = DF_TEX0;
    dc.nFlags2 = bSkyGlow ? DF2_SKY_GLOW : 0;
    dc.nTex0 = pTex->GetSRV();
    dc.nSamplers = XR_SAMPLER_LINEAR_CLAMP;
    Set4(dc.vColor, 1, 1, 1, fAlpha);
    if (m_pFrameDump)
      DumpDraw(dc, Key, pTex);
    DrawImmediate(Key, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, VERTEX_FORMAT_P3F_TEX2F, pVerts, nVerts);
  };
  const struct_VERTEX_FORMAT_P3F_TEX2F Top[4] =
  {
    { Vec3(-32, -32, 32), { 1, 0 } },
    { Vec3( 32, -32, 32), { 1, 1 } },
    { Vec3(-32,  32, 32), { 0, 0 } },
    { Vec3( 32,  32, 32), { 0, 1 } },
  };
  Draw(0, Top, 4);
  for (const SSide &s : s_Sides)
  {
    const struct_VERTEX_FORMAT_P3F_TEX2F Verts[6] =
    {
      { Vec3(s.x0, s.y0, 32), { 1, s.vTop } },
      { Vec3(s.x1, s.y1, 32), { 0, s.vTop } },
      { Vec3(s.x0, s.y0, z1), { 1, 0.5f } },
      { Vec3(s.x1, s.y1, z1), { 0, 0.5f } },
      { Vec3(s.x0, s.y0, z2), { 1, 0.5f } },
      { Vec3(s.x1, s.y1, z2), { 0, 0.5f } },
    };
    Draw(s.nTex, Verts, 6);
  }

  // The layers over the box, in the sky's own axes: the world's turned a quarter about z (x_sky =
  // -y, y_sky = x; the box's top above has u = (x_sky + 32) / 64, v = (y_sky + 32) / 64 in them),
  // turned on by Turn as the box (the sky's axes are the object's: x_sky its first row). A
  // dome around the camera, its top at z = 8 over a ring of radius 16 at z = 0 and one of radius 32
  // at z = -8, in 9 segments of 40 degrees from the y_sky axis towards x_sky; white, opaque up to the
  // inner ring and transparent at the outer one (the dome goes on to radius 48 at z = -16, all of it
  // transparent: not drawn). The texture * the vertex colour (not faded by the sky's alpha), u and v
  // from the layer's planes over the position in the sky's axes; blended as the layer's Blend, no
  // depth test or writes, no fog.
  const float t = iTimer ? iTimer->GetCurrTime() : 0.0f;
  for (size_t l = 0; l < pSkyShader->Layers.size() && l < Box->Layers.size(); l++)
  {
    const SSkyLayer &Layer = pSkyShader->Layers[l];
    CTexture *pTex = Box->Layers[l];
    if (!pTex || !pTex->IsTextureLoaded() || pTex->IsCube())
      continue;
    float PlaneS[4], PlaneT[4];
    for (int i = 0; i < 4; i++)
    {
      PlaneS[i] = Layer.PlaneS[i] + Layer.TimeS[i] * t;
      PlaneT[i] = Layer.PlaneT[i] + Layer.TimeT[i] * t;
    }
    const auto Vertex = [&](float fRadius, float fAngle, float z, uint8 nAlpha)
    {
      const Vec3 vSky(fRadius * cosf(fAngle), fRadius * sinf(fAngle), z);
      struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F v;
      v.xyz = Vec3(vSky.y, -vSky.x, vSky.z);
      v.color.dcolor = 0x00ffffff | (uint32)nAlpha << 24;
      v.st[0] = PlaneS[0] * vSky.x + PlaneS[1] * vSky.y + PlaneS[2] * vSky.z + PlaneS[3];
      v.st[1] = PlaneT[0] * vSky.x + PlaneT[1] * vSky.y + PlaneT[2] * vSky.z + PlaneT[3];
      return v;
    };
    struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F Top[20], Ring[20];
    for (int i = 0; i < 10; i++)
    {
      const float fAngle = DEG2RAD(90.0f - 40.0f * i);
      Top[i * 2] = Vertex(0, 0, 8, 255);
      Top[i * 2 + 1] = Ring[i * 2] = Vertex(16, fAngle, 0, 255);
      Ring[i * 2 + 1] = Vertex(32, fAngle, -8, 0);
    }
    SPipelineKey LayerKey = Key;
    LayerKey.nState = GS_NODEPTHTEST | Layer.nBlend;
    SDrawConstants dc = DefaultDrawConstants();
    memcpy(dc.mWorldViewProj, ViewProj.data, sizeof(dc.mWorldViewProj));
    if (m_bUpscaling)
      memcpy(dc.mPrevWorldViewProj, PrevViewProj.data, sizeof(dc.mPrevWorldViewProj));
    dc.nFlags = DF_TEX0 | DF_VCOLOR;
    dc.nFlags2 = bSkyGlow ? DF2_SKY_GLOW : 0;
    dc.nTex0 = pTex->GetSRV();
    dc.nSamplers = XR_SAMPLER_LINEAR_WRAP;
    if (m_pFrameDump)
    {
      fprintf(m_pFrameDump.get(), "  sky layer %d '%s' u (%g %g %g %g) v (%g %g %g %g) at time %.3f\n", (int)l, Layer.Map.c_str(), PlaneS[0],
              PlaneS[1], PlaneS[2], PlaneS[3], PlaneT[0], PlaneT[1], PlaneT[2], PlaneT[3], t);
      DumpDraw(dc, LayerKey, pTex);
    }
    DrawImmediate(LayerKey, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, VERTEX_FORMAT_P3F_COL4UB_TEX2F, Top, 20);
    DrawImmediate(LayerKey, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, VERTEX_FORMAT_P3F_COL4UB_TEX2F, Ring, 20);
  }

  // The fog over the box's lower part (d3d12_SkyFogBand; SkyFogBand.h), as the D3D9 renderer draws it after the box with
  // the frame's fog ending before 256 m (Swamp, Volcano): the box's edges and its bottom near the horizon, which
  // the far ground's fog does not reach, under an even fog. A ring of radius 32 in the box's axes (as the box, turned by
  // Turn), its 12 segments from the y axis on, in the fog's colour: opaque from 32 below its edge up to the edge, then
  // fading out over the 16 above. Not faded by the sky's alpha, blended by its own, no depth test or writes, no fog, and
  // not brighter towards the sun with HDR (as the fog over the far ground below it).
  if (CV_d3d12_SkyFogBand && SkyFogBand::Drawn(m_fFogEnd))
  {
    const float fEdge = SkyFogBand::Edge(m_fFogEnd, m_Camera.GetPos().z);
    const auto Byte = [](float c) { return (uint8)std::clamp((int)(c * 255 + 0.5f), 0, 255); };
    constexpr int N = 2 * (SkyFogBand::SEGMENTS + 1);
    struct_VERTEX_FORMAT_P3F_COL4UB Upper[N], Lower[N];
    for (int i = 0; i <= SkyFogBand::SEGMENTS; i++)
    {
      const float fAngle = DEG2RAD(90.0f + 360.0f / SkyFogBand::SEGMENTS * i);
      const float x = SkyFogBand::RADIUS * cosf(fAngle), y = SkyFogBand::RADIUS * sinf(fAngle);
      const auto Vertex = [&](float z, uint8 nAlpha)
      {
        struct_VERTEX_FORMAT_P3F_COL4UB v;
        v.xyz = Vec3(x, y, z);
        // A D3DCOLOR: B, G, R, A (Common.hlsli's DecodeVertexColor).
        v.color.bcolor[0] = Byte(m_FogColor[2]);
        v.color.bcolor[1] = Byte(m_FogColor[1]);
        v.color.bcolor[2] = Byte(m_FogColor[0]);
        v.color.bcolor[3] = nAlpha;
        return v;
      };
      Upper[i * 2] = Vertex(fEdge, 255);
      Upper[i * 2 + 1] = Vertex(fEdge + SkyFogBand::FADE, 0);
      Lower[i * 2] = Vertex(fEdge - SkyFogBand::BELOW, 255);
      Lower[i * 2 + 1] = Vertex(fEdge, 255);
    }
    SPipelineKey BandKey = Key;
    BandKey.nState = GS_NODEPTHTEST | GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA;
    SDrawConstants dc = DefaultDrawConstants();
    memcpy(dc.mWorldViewProj, ViewProj.data, sizeof(dc.mWorldViewProj));
    if (m_bUpscaling)
      memcpy(dc.mPrevWorldViewProj, PrevViewProj.data, sizeof(dc.mPrevWorldViewProj));
    dc.nFlags = DF_VCOLOR;
    if (m_pFrameDump)
    {
      fprintf(m_pFrameDump.get(), "  sky fog band: edge z %.3f (fog end %g, camera z %.2f), colour (%.3f %.3f %.3f)\n", fEdge, m_fFogEnd,
              m_Camera.GetPos().z, m_FogColor[0], m_FogColor[1], m_FogColor[2]);
      DumpDraw(dc, BandKey, nullptr);
    }
    DrawImmediate(BandKey, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, VERTEX_FORMAT_P3F_COL4UB, Upper, N);
    DrawImmediate(BandKey, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, VERTEX_FORMAT_P3F_COL4UB, Lower, N);
  }
}

void CD3D12Renderer::SortSprites(SpriteOrder::SRun &Run) const
{
  // Back to front by the centre of each one's vertices, as the original draws them: in the engine's order Volcano's heat
  // haze over the lava laid the scene behind it over a nearer smoke, each burst of new particles another share of it.
  Run = {};
  const std::span<const SSceneSprite> Sprites = m_pScene->GetSprites();
  if (Sprites.empty())
    return;
  const std::span<const SColorVert> Verts = m_pScene->GetSpriteVerts();
  static_assert(sizeof(SColorVert) % sizeof(float) == 0 && offsetof(SColorVert, vert) == 0);
  I3DEngine *p3DEngine = iSystem ? iSystem->GetI3DEngine() : nullptr;
  const Vec3 vCam = m_Camera.GetPos();
  const float fWaterZ = p3DEngine ? p3DEngine->GetWaterLevel() : -FLT_MAX;
  const bool bCameraUnder = vCam.z < fWaterZ;
  Run.Dist2.assign(Sprites.size(), 0.0f);
  std::vector<char> Past(Sprites.size(), 0);
  for (size_t i = 0; i < Sprites.size(); i++)
  {
    const SSceneSprite &Sprite = Sprites[i];
    if (Sprite.nVerts <= 0 || Sprite.nFirstVert < 0 || Sprite.nFirstVert + Sprite.nVerts > (int)Verts.size())
      continue;
    const std::span<const SColorVert> v = Verts.subspan(Sprite.nFirstVert, Sprite.nVerts);
    Run.Dist2[i] = SpriteOrder::CentreDistance2(&v[0].vert.x, Sprite.nVerts, (int)(sizeof(SColorVert) / sizeof(float)), vCam.x, vCam.y, vCam.z);
    Past[i] = std::all_of(v.begin(), v.end(), [&](const SColorVert &a) { return bCameraUnder ? a.vert.z > fWaterZ : a.vert.z < fWaterZ; });
  }
  SpriteOrder::BackToFront(Run.Dist2, CV_d3d12_SpriteSort > 0, Run.Order);
  Run.nPast = SpriteOrder::PastFirst(Past, Run.Order);
}

void CD3D12Renderer::DrawSprites(SpriteOrder::SRun &Order, int nEnd)
{
  // Particles: camera facing quads in world space, the object's texture (m_NumCM) and blending
  // (m_RenderState), depth tested without depth writes. Colour (the vertex colour + the object's
  // ambient colour, each channel at most 1) * texture, alpha vertex alpha * texture alpha. Those of a
  // heat haze shader ripple the scene behind them instead (SetupHeatHazeDraw).
  const std::span<const SSceneSprite> Sprites = m_pScene->GetSprites();
  const std::span<const SColorVert> Verts = m_pScene->GetSpriteVerts();
  const std::span<const ushort> Inds = m_pScene->GetSpriteIndices();
  std::vector<struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F> BatchVerts;
  std::vector<ushort> BatchInds;
  const Matrix44 ViewProj = m_CameraView * m_ProjMatrix;
  m_fDepthMin = 0;
  m_fDepthMax = 1;
  m_bItemScissor = false;
  auto At = [&](size_t k) -> const SSceneSprite & { return Sprites[Order.Order[k]]; };
  // One draw per run of sprites with the same texture, blending and shader (each sprite has an object
  // of its own; the ambient colour goes into the vertices).
  auto SameDraw = [](const SSceneSprite &a, const SSceneSprite &b)
  {
    return a.pObj && b.pObj && a.pObj->m_NumCM == b.pObj->m_NumCM && a.nShaderID == b.nShaderID &&
           (a.pObj->m_RenderState & GS_BLEND_MASK) == (b.pObj->m_RenderState & GS_BLEND_MASK);
  };
  const size_t nLast = (size_t)nEnd;
  for (size_t nRun = std::exchange(Order.nNext, nEnd); nRun < nLast;)
  {
    const CCObject *pObj = At(nRun).pObj;
    if (!pObj)
    {
      nRun++;
      continue;
    }
    // Heat haze (its shader's draw class): the scene behind rippled, or nothing (r_HeatHaze 0, the
    // reflections); never the particle texture.
    CShader *pShader = m_pShaders ? m_pShaders->GetByID(At(nRun).nShaderID) : nullptr;
    const bool bHaze = pShader && pShader->GetDrawClass() == eDC_HeatHaze;
    BatchVerts.clear();
    BatchInds.clear();
    int nCount = 0;
    size_t nNext = nRun;
    for (; nNext < nLast && SameDraw(At(nNext), At(nRun)); nNext++)
    {
      const SSceneSprite &Sprite = At(nNext);
      if (Sprite.nVerts <= 0 || Sprite.nIndices <= 0 ||
          Sprite.nFirstVert + Sprite.nVerts > (int)Verts.size() || Sprite.nFirstIndex + Sprite.nIndices > (int)Inds.size())
        continue;
      // The engine's colours are bytes R, G, B, A; the vertex format's B, G, R, A.
      const Vec3 &Amb = Sprite.pObj->m_AmbColor;
      const int nAmb[3] = { (int)(std::clamp(Amb.z, 0.0f, 1.0f) * 255 + 0.5f), (int)(std::clamp(Amb.y, 0.0f, 1.0f) * 255 + 0.5f),
                            (int)(std::clamp(Amb.x, 0.0f, 1.0f) * 255 + 0.5f) };
      // 16 bit indices.
      if (!BatchVerts.empty() && BatchVerts.size() + Sprite.nVerts > 0xFFFF)
        break;
      const size_t nBase = BatchVerts.size();
      BatchVerts.resize(nBase + Sprite.nVerts);
      for (int i = 0; i < Sprite.nVerts; i++)
      {
        const SColorVert &v = Verts[Sprite.nFirstVert + i];
        struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F &o = BatchVerts[nBase + i];
        o.xyz = v.vert;
        o.color.bcolor[0] = (uint8)std::min(v.color.bcolor[2] + nAmb[0], 255);
        o.color.bcolor[1] = (uint8)std::min(v.color.bcolor[1] + nAmb[1], 255);
        o.color.bcolor[2] = (uint8)std::min(v.color.bcolor[0] + nAmb[2], 255);
        o.color.bcolor[3] = v.color.bcolor[3];
        o.st[0] = v.dTC[0];
        o.st[1] = v.dTC[1];
      }
      for (int i = 0; i < Sprite.nIndices; i++)
        BatchInds.push_back((ushort)(nBase + Inds[Sprite.nFirstIndex + i]));
      nCount++;
    }
    nRun = nNext;
    if (BatchVerts.empty())
      continue;

    SPipelineKey Key = {};
    const uint32 nBlend = pObj->m_RenderState & GS_BLEND_MASK;
    Key.nState = nBlend ? nBlend : (GS_BLSRC_SRCALPHA | GS_BLDST_ONEMINUSSRCALPHA);
    Key.nProgram = eD3D12P_General;
    Key.nCull = R_CULL_NONE;
    SDrawConstants dc = DefaultDrawConstants();
    memcpy(dc.mWorldViewProj, ViewProj.data, sizeof(dc.mWorldViewProj));
    SetStaticMotion(dc);
    dc.nFlags = DF_VCOLOR;
    // An additive one (fire, sparks, explosions) with r_HDRRendering brighter in its core.
    if ((Key.nState & GS_BLDST_MASK) == GS_BLDST_ONE)
      SetHdrCore(dc, CV_d3d12_HDRGlow, Key.nState);
    CTexture *pTex = m_pTextures ? m_pTextures->GetByID(pObj->m_NumCM) : nullptr;
    if (bHaze)
    {
      if (!SetupHeatHazeDraw(Key, dc))
      {
        if (m_pFrameDump)
          fprintf(m_pFrameDump.get(), "  sprites: %d of heat haze (%s), not drawn\n", nCount, pShader->GetName());
        continue;
      }
      pTex = nullptr;
    }
    else if (pTex && !pTex->IsCube())
    {
      dc.nFlags |= DF_TEX0;
      dc.nTex0 = pTex->GetSRV();
      dc.nSamplers = pTex->GetSampler();
    }
    // Fog: an added one (fire, smoke, glows) fades towards black. Towards the fog's colour each of its quads would
    // add that colour over all of it, also where its texture is black: Volcano's smoke over the lava (ONE, ONE,
    // dozens of quads) was white.
    if (m_bFog && !bHaze)
    {
      dc.nFlags |= DF_FOG;
      if ((Key.nState & GS_BLDST_MASK) == GS_BLDST_ONE)
        dc.nFlags2 |= DF2_FOG_BLACK;
    }
    if (m_pFrameDump)
    {
      const UCol &c = Verts[At(nNext - 1).nFirstVert].color;
      const Vec3 &Amb = pObj->m_AmbColor;
      fprintf(m_pFrameDump.get(), "  sprites: %d (%d verts), texture %d, shader %s%s, state 0x%x, sort %g, first amb (%.2f %.2f %.2f), a vertex colour's bytes %u %u %u %u\n",
              nCount, (int)BatchVerts.size(), pObj->m_NumCM, pShader ? pShader->GetName() : "-", bHaze ? " (heat haze)" : "", pObj->m_RenderState,
              pObj->m_SortId, Amb.x, Amb.y, Amb.z, c.bcolor[0], c.bcolor[1], c.bcolor[2], c.bcolor[3]);
      DumpDraw(dc, Key, pTex);
    }
    DrawImmediate(Key, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, VERTEX_FORMAT_P3F_COL4UB_TEX2F, BatchVerts.data(), (int)BatchVerts.size(),
      BatchInds.data(), (int)BatchInds.size());
  }
}
