// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Scene.cpp
//	Description: The scene of a frame: EF_StartEf .. EF_EndEf3D, the render
//	items and their order, lights, particle sprites, fog volumes.
//
//////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include "Renderer.h"
#include "Scene.h"
#include "FogVolume.h"
#include "UnderwaterBody.h"
#include "BlendOrder.h"
#include "Texture.h"

#include <ICryAnimation.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

int ScreenElementRank(const CRendElement *pRE)
{
  switch (pRE->m_Type)
  {
  case eDATA_Flare:         return 1;
  case eDATA_2DQuad:        return 2;
  case eDATA_Glare:
  case eDATA_HDRProcess:
  case eDATA_FlashBang:     return 3;
  case eDATA_ScreenProcess: return 4;
  default:                  return 0;
  }
}

namespace
{
  //! CLeafBuffer::CheckUpdate flag for the buffers of characters: their skinned vertices arrive
  //! after it (IDeformableRenderMesh::ProcessSkinning).
  constexpr int nCheckUpdate_Character = 0x10;

  //! The shader an item is drawn with: the template nTempl of the shader (-1: its preferred one,
  //! user templates from EFT_USER_FIRST), the shader itself when it has none.
  CShader *ResolveShader(IShader *pEf, int nTempl)
  {
    IShader *pSh = pEf->GetTemplate(nTempl < -1 ? -1 : nTempl);
    return static_cast<CShader *>(pSh ? pSh : pEf);
  }

  //! How an item is drawn: the shader's draw class; resources with an opacity below 1 make an
  //! opaque class alpha blended (as SShaderItem::IsTransparent). The vertex coloured classes
  //! (vegetation) stay and are blended with their colours (IsBlendedVColor).
  EDrawClass DrawClassOf(CShader *pSh, SRenderShaderResources *pRes)
  {
    EDrawClass eDC = pSh->GetDrawClass();
    if (pRes && pRes->m_Opacity < 1.0f)
    {
      switch (eDC)
      {
      case eDC_Opaque:
      case eDC_AlphaTest:
        eDC = eDC_AlphaBlend;
        break;
      default:
        break;
      }
    }
    return eDC;
  }

  bool IsWaterClass(EDrawClass eDC)
  {
    return eDC == eDC_Water || eDC == eDC_WaterBeach;
  }

  //! The object's origin lies by the part's vertices (BlendOrder.h; their box is the vertex container's).
  bool OriginByGeometry(const SRenderItem &it)
  {
    if (it.pRE->m_Type != eDATA_OcLeaf)
      return false;
    // A character's are skinned in its object's space, their box never set.
    if (it.pObj->m_pCharInstance)
      return true;
    const CREOcLeaf *pLeaf = static_cast<const CREOcLeaf *>(it.pRE);
    if (!pLeaf->m_pBuffer)
      return false;
    const CLeafBuffer *pVC = pLeaf->m_pBuffer->GetVertexContainer();
    const Vec3 &a = pVC->m_vBoxMin, &b = pVC->m_vBoxMax;
    const float vMin[3] = { a.x, a.y, a.z }, vMax[3] = { b.x, b.y, b.z };
    return BlendOrder::OriginByBox(vMin, vMax);
  }

  bool IsBlendedClass(EDrawClass eDC)
  {
    return eDC == eDC_AlphaBlend || eDC == eDC_Additive || eDC == eDC_ProcFlare || eDC == eDC_FogLayer || eDC == eDC_ScopeLens ||
           eDC == eDC_ScreenTex || eDC == eDC_ScreenBump || eDC == eDC_Mirror || eDC == eDC_ShaderFxBlend || IsWaterClass(eDC);
  }

  //! The order of the passes of an object drawn one over another: its first pass, its light
  //! passes (FOB_LIGHTPASS), its fog volume pass (eS_FogShader, FOB_FOGPASS).
  uint64 PassOrder(const SRenderItem &it)
  {
    if (it.bFogPass || (it.nSort & ~EFSLIST_MASK) == eS_FogShader || (it.pObj->m_ObjFlags & FOB_FOGPASS))
      return 2;
    return (it.pObj->m_ObjFlags & FOB_LIGHTPASS) ? 1 : 0;
  }

  //! Rendering order of the EFSLIST_* lists of the SDK (IShader.h).
  int PassRank(int nSort)
  {
    switch ((nSort & EFSLIST_MASK) >> 28)
    {
    case EFSLIST_PREPROCESS_ID: return 0;
    case EFSLIST_STENCIL_ID:    return 1;
    case EFSLIST_UNSORTED_ID:   return 2;
    case EFSLIST_GENERAL_ID:    return 3;
    case EFSLIST_DISTSORT_ID:   return 4;
    case EFSLIST_LAST_ID:       return 5;
    default:                    return 3;
    }
  }

  int SortGroup(int nSort)
  {
    return std::clamp(nSort & ~EFSLIST_MASK, 0, (int)eS_Max - 1);
  }

  //! An object the engine fades in or out by its distance (SRendParams::fAlpha below 1: CLeafBuffer::Render sets
  //! FOB_HASALPHA, the alpha in its colour) drawn blended by that alpha (d3d12_FadeBlend): its opaque and alpha tested
  //! surfaces, and the decals multiplied over them (they write no depth: drawn over what the object no longer hides, in
  //! the opaque list they multiplied the scene behind it). The original draws such an object after the water among the
  //! blended surfaces (SRCALPHA, INVSRCALPHA, no depth writes; its ambient pass's alpha the object's squared, c0.w);
  //! drawn opaque the crates and the gas cylinders on Carrier's deck popped in at the far end of their fade. The class stays:
  //! the sun's cascades and the scene for rays take the object as before. With the path tracer as well (d3d12_PTFadeBlend):
  //! blended over its frame after the trace, with the raster's light; kept whole in its G-buffer, the crates stood there
  //! from the far end of their fade (alpha 0.00), and dissolved there by a noise the upscaler and the paths' denoiser threw
  //! the pixels' history away (crate, sky, crate), a lattice. Not for the first person weapon.
  bool IsFadeItem(const SRenderItem &it)
  {
    if (!g_pRenderer || !g_pRenderer->CV_d3d12_FadeBlend || !it.pRE || it.pRE->m_Type != eDATA_OcLeaf)
      return false;
    if (!(it.pObj->m_ObjFlags & FOB_HASALPHA) || (it.pObj->m_ObjFlags & FOB_NEAREST) || !(it.pObj->m_Color.a < 1.0f))
      return false;
    if (it.eDrawClass != eDC_Opaque && it.eDrawClass != eDC_AlphaTest && it.eDrawClass != eDC_Modulate)
      return false;
    return SortGroup(it.nSort) != eS_Nearest && (!g_pRenderer->WantsPathTracing() || g_pRenderer->CV_d3d12_PTFadeBlend > 0);
  }

  ERenderList ChooseList(const SRenderItem &it)
  {
    const int nList = (it.nSort & EFSLIST_MASK) >> 28;
    if (ScreenElementRank(it.pRE) || nList == EFSLIST_LAST_ID || nList == EFSLIST_DISTSORT_ID)
      return eRL_Blended;
    // The first person weapon: everything sorted eS_Nearest. A blended object with FOB_NEAREST
    // alone (the muzzle flash) is drawn among the blended ones, after the weapon.
    if (SortGroup(it.nSort) == eS_Nearest)
      return eRL_Nearest;
    // (with the path tracer the grass that fades in or out is alpha tested among the opaque surfaces: the paths light
    // what is in its G-buffer; DrawLeafItem; not the water plants: PathTestsFadingPlant)
    if (IsBlendedClass(it.eDrawClass) || it.bFade || (IsBlendedVColor(it.eDrawClass, it.pRes, it.pObj) && !PathTestsFadingPlant(it)))
      return eRL_Blended;
    if (it.pObj->m_ObjFlags & FOB_NEAREST)
      return eRL_Nearest;
    return eRL_Opaque;
  }

  //! Ascending in the distance: unsigned compare of the bits of a float >= 0.
  uint32 DistanceBits(float fDist)
  {
    return std::bit_cast<uint32>(fDist > 0 ? fDist : 0.0f);
  }

  //! Ascending from far to near (32 bits).
  uint64 FarFirstBits(float fDist)
  {
    return (uint64)(0xFFFFFFFFu - DistanceBits(fDist));
  }

  //! The lowest and the highest point of an element's leaf buffer box in the world; -FLT_MAX and
  //! FLT_MAX without one.
  std::pair<float, float> ZRange(const SRenderItem &it)
  {
    const std::pair<float, float> None = { -FLT_MAX, FLT_MAX };
    if (it.pRE->m_Type != eDATA_OcLeaf)
      return None;
    CREOcLeaf *pLeaf = static_cast<CREOcLeaf *>(it.pRE);
    if (!pLeaf->m_pBuffer)
      return None;
    const CLeafBuffer *pVC = pLeaf->m_pBuffer->GetVertexContainer();
    const Vec3 &a = pVC->m_vBoxMin, &b = pVC->m_vBoxMax;
    if (!(a.x <= b.x && a.y <= b.y && a.z <= b.z))
      return None;
    const float *m = it.pObj->m_Matrix.data;
    float fBottom = FLT_MAX, fTop = -FLT_MAX;
    for (int i = 0; i < 8; i++)
    {
      const float x = (i & 1) ? b.x : a.x, y = (i & 2) ? b.y : a.y, z = (i & 4) ? b.z : a.z;
      const float fZ = x * m[2] + y * m[6] + z * m[10] + m[14];
      fBottom = std::min(fBottom, fZ);
      fTop = std::max(fTop, fZ);
    }
    return { fBottom, fTop };
  }

  //! fWaterZ: the ocean's level, under which blended objects (water plants faded by the engine)
  //! count as under water; bUnderWater: the camera is under it.
  uint64 MakeSortKey(const SRenderItem &it, float fWaterZ, bool bUnderWater)
  {
    const uint64 nPass = (uint64)PassRank(it.nSort);
    const uint64 nGroup = (uint64)SortGroup(it.nSort);
    const bool bBlended = IsBlendedClass(it.eDrawClass);
    if (it.eList == eRL_Blended)
    {
      if (const int nRank = ScreenElementRank(it.pRE); nRank || nPass == 5)
      {
        // Over the scene: flares, screen quads, screen effects, then by sort group.
        return (1ull << 63) | ((uint64)nRank << 56) | (nGroup << 48);
      }
      // Blended objects wholly on the far side of the ocean's surface (under it, or with the camera
      // under the water above it) first, far to near: the water shows them through the scene it
      // copies (refracted, in its fog, under its reflection). Then the water surfaces (they show
      // what the scene left behind them) by sort group (the ocean and water volumes before the
      // beach), then the rest far to near.
      if (IsWaterClass(it.eDrawClass))
        return (1ull << 61) | (nGroup << 32) | FarFirstBits(it.fDistance);
      // Far to near by the object's origin, as the original: a part's centre may come nearer than a smaller object inside
      // its object (Training's first cut scene: the ruin's moss over the gradient the camera carries for the fade). Its
      // parts keep their order by their centres, each part's passes together.
      const uint64 nFarToNear = (FarFirstBits(BlendDistance(it)) << 29) | ((FarFirstBits(it.fDistance) >> 5) << 2) | PassOrder(it);
      const auto [fBottom, fTop] = ZRange(it);
      if (it.eDrawClass != eDC_Additive && it.eDrawClass != eDC_ProcFlare && (bUnderWater ? fBottom > fWaterZ : fTop < fWaterZ))
        return nFarToNear;
      return (1ull << 62) | nFarToNear;
    }
    // Opaque and nearest: by pass, sort group, shader and resources; in the nearest list the
    // blended ones after the opaque ones, far to near.
    uint64 nKey = (nPass << 60) | (nGroup << 55);
    if (it.eList == eRL_Nearest && bBlended)
      return (1ull << 63) | nKey | (FarFirstBits(it.fDistance) >> 9);
    // In a sort group the caustics come after the terrain and the opaque objects (over what they
    // left of the terrain), the terrain's shadows after them (they replace the shadowed terrain),
    // the light passes of the objects lit in passes and of the terrain after everything they add
    // to, the decals multiplied in (they write no depth) after the lit surfaces under them, the fog
    // volume passes over all of it.
    const uint64 nRank = it.eDrawClass == eDC_Caustics                                              ? 1
                         : it.eDrawClass == eDC_TerrainShadow                                       ? 2
                         : (it.pObj->m_ObjFlags & FOB_LIGHTPASS) || it.eDrawClass == eDC_TerrainLight ? 3
                         : it.eDrawClass == eDC_Modulate                                            ? 4
                         : PassOrder(it) == 2                                                       ? 5
                                                                                                    : 0;
    const uint64 nShader = (uint64)(it.pShader->GetID() & 0xFFFFF);
    const uint64 nRes = it.pRes ? (uint64)(uint32)it.pRes->m_Id : 0;
    return nKey | (nRank << 52) | (nShader << 32) | nRes;
  }

  //! The vertex format the leaf buffer of an element is checked with: the format of the
  //! buffer that holds its vertices (the draw classes of this renderer take every format). The
  //! lit draw classes ask for normals as well (P3F_N_TEX2F) when the buffer keeps them outside
  //! its vertices (m_TempNormals of a mesh with vertex colours): such an object is lit per vertex
  //! like any other, its vertex colours are not used (but by the templates coloured by them).
  int VertexFormatOf(const SRenderItem &it)
  {
    if (it.pRE->m_Type == eDATA_OcLeaf)
    {
      CREOcLeaf *pLeaf = static_cast<CREOcLeaf *>(it.pRE);
      if (pLeaf->m_pBuffer)
      {
        const CLeafBuffer *pVC = pLeaf->m_pBuffer->GetVertexContainer();
        const bool bLit = (it.eDrawClass == eDC_Opaque || it.eDrawClass == eDC_AlphaTest || it.eDrawClass == eDC_AlphaBlend) &&
                          it.pShader->GetProps().eLighting != ELighting::VColor;
        if (bLit && pVC->m_TempNormals)
          return VERTEX_FORMAT_P3F_N_TEX2F;
        return pVC->m_nVertexFormat;
      }
    }
    return it.pShader->GetVertexFormat();
  }

  //! With bump mapping on and r_Parallax or r_PbrNormals, whether the diffuse texture of a lit element's material has the
  //! RayMaster maps those draw (Draw3D.cpp's DrawLeafItem): looked for here, once a texture (CTextureManager::FindPbrCompanions),
  //! before the frame's draws (with r_PbrRoughness too, its highlights' roughness). Not a character's (its tangents are the
  //! bind pose's without EF_NEEDTANGENTS): its maps looked for with r_PbrRoughness alone.
  bool WantsPbrMaps(const SRenderItem &it)
  {
    if (!g_pRenderer || g_pRenderer->CV_r_Quality_BumpMapping <= 0 ||
        (!g_pRenderer->CV_r_Parallax && !g_pRenderer->CV_r_PbrNormals && !g_pRenderer->CV_r_PbrRoughness) || !it.pRes ||
        (it.pObj->m_pCharInstance && !g_pRenderer->CV_r_PbrRoughness) || !g_pRenderer->m_pTextures)
      return false;
    if (it.eDrawClass != eDC_Opaque && it.eDrawClass != eDC_AlphaTest && it.eDrawClass != eDC_AlphaBlend)
      return false;
    CTexture *pTex = GetDiffuseTexture(it.pRes);
    if (!pTex)
      return false;
    g_pRenderer->m_pTextures->FindPbrCompanions(pTex);
    // A character's maps for its highlights' roughness alone (r_PbrRoughness: no tangent stream).
    if (it.pObj->m_pCharInstance)
      return false;
    return (g_pRenderer->ParallaxDepthOf(*pTex) > 0 && pTex->m_pPbrM && !pTex->m_pPbrM->m_bFlatHeight) ||
           (g_pRenderer->CV_r_PbrNormals && pTex->m_pPbrN);
  }

  //! d3d12_RTPbrReflections: whether a lit element's diffuse texture has the RayMaster maps of a metal or a smooth
  //! material (CD3D12Renderer::PbrReflects; looked for by WantsPbrMaps before): the scene for rays is built for them.
  bool ReflectsByRays(const SRenderItem &it)
  {
    if (!g_pRenderer || !it.pRes || (it.eDrawClass != eDC_Opaque && it.eDrawClass != eDC_AlphaTest))
      return false;
    const CTexture *pTex = GetDiffuseTexture(it.pRes);
    return pTex && pTex->m_bPbrLooked && g_pRenderer->PbrReflects(*pTex);
  }

  //! The CheckUpdate flags of an element: characters get nCheckUpdate_Character; with bump mapping
  //! on, a material lit per pixel that has a normal map asks for the tangent stream too
  //! (VSM_TANGENTS; a character's tangents are skinned when the material reports EF_NEEDTANGENTS),
  //! and so one whose texture has the RayMaster maps (WantsPbrMaps).
  int CheckUpdateFlagsOf(const SRenderItem &it)
  {
    int nFlags = it.pObj->m_pCharInstance ? nCheckUpdate_Character : 0;
    const SRenderShaderResources *pRes = it.pRes;
    auto Named = [pRes](int nSlot) { return pRes->m_Textures[nSlot] && !pRes->m_Textures[nSlot]->m_Name.empty(); };
    if (pRes && g_pRenderer && g_pRenderer->CV_r_Quality_BumpMapping > 0 && it.pShader->GetProps().bPixelLighting &&
      (Named(EFTT_NORMALMAP) || Named(EFTT_BUMP)))
      nFlags |= VSM_TANGENTS;
    if (WantsPbrMaps(it))
      nFlags |= VSM_TANGENTS;
    return nFlags;
  }
}

EBlendStage BlendStage(const SRenderItem &it)
{
  return it.nSortKey >> 63 ? eBS_OverScene : it.nSortKey >> 62 ? eBS_FarToNear : it.nSortKey >> 61 ? eBS_Water : eBS_Past;
}

float BlendDistance(const SRenderItem &it)
{
  return g_pRenderer && g_pRenderer->CV_d3d12_BlendSortObject > 0 ? it.fObjectDistance : it.fDistance;
}

bool PathTestsFadingPlant(const SRenderItem &it)
{
  if (it.eDrawClass != eDC_AlphaTestVColor || !g_pRenderer || !g_pRenderer->WantsPathTracing())
    return false;
  if (g_pRenderer->CV_d3d12_PTWaterPlants <= 0)
    return true;
  I3DEngine *p3DEngine = iSystem ? iSystem->GetI3DEngine() : nullptr;
  return !p3DEngine || ZRange(it).first >= p3DEngine->GetWaterLevel();
}

bool LooksPastUnderwater(const SRenderItem &it, float fLevel, float fCameraZ)
{
  // Only a character whose origin is under the level is scanned (the rest stay, a cheap test first).
  const float *m = it.pObj ? it.pObj->m_Matrix.data : nullptr;
  if (!it.pRE || !m || it.pRE->m_Type != eDATA_OcLeaf || !it.pObj->m_pCharInstance || m[14] >= fLevel || fCameraZ <= fLevel)
    return false;
  // Its skinned vertices, in the video copy (PrepareItems skinned them before the lists).
  CLeafBuffer *pLB = static_cast<CREOcLeaf *>(it.pRE)->m_pBuffer;
  const CVertexBuffer *pVB = pLB ? pLB->GetVertexContainer()->m_pVertexBuffer : nullptr;
  if (!pVB)
    return false;
  const UnderwaterBody::SSpan Span =
    UnderwaterBody::ZSpan(pVB->m_VS[VSF_GENERAL].m_VData, pVB->m_NumVerts, CD3D12Pipeline::GetVertexSize(pVB->m_vertexformat), m);
  return UnderwaterBody::LooksPast(true, Span, fLevel, fCameraZ);
}

//////////////////////////////////////////////////////////////////////////
// CScene

CScene::CScene() = default;

CScene::~CScene()
{
  Shutdown();
}

bool CScene::Init()
{
  m_bShutdown = false;
  if (!m_pDefaultObject)
  {
    m_pDefaultObject = std::make_unique<CCObject>();
    m_pDefaultObject->Init();
    m_pDefaultObject->m_Id = -1;
  }
  m_TempObjects.reserve(1024);
  if (CCObject::m_Waves.GetSize() < 1024)
    CCObject::m_Waves.Alloc(1024);
  if (CCObject::m_Waves.Num() == 0)
  {
    CCObject::m_Waves.AddIndex(1);
    CCObject::m_Waves[0] = SWaveForm2();
  }
  CCObject::m_ObjMatrices.reserve(1024);
  m_nDepth = 0;
  m_nDrawing = 0;
  m_nResetFrame = -1;
  return true;
}

void CScene::Shutdown()
{
  if (m_bShutdown)
    return;
  m_bShutdown = true;
  for (SSceneSlot &s : m_Slots)
  {
    s = SSceneSlot();
  }
  m_nDepth = 0;
  m_nDrawing = 0;
  m_nOverflow = 0;
  DestroyEngineElements();
  std::vector<CREScreenProcess *>().swap(m_ScreenProcesses);
  std::vector<std::unique_ptr<CCObject>>().swap(m_TempObjects);
  std::vector<const CLeafBuffer *>().swap(m_TempMeshes);
  m_MeshPoses = CMeshPoses();
  m_nTempUsed = 0;
  std::vector<SPermanent>().swap(m_Permanent);
  m_pDefaultObject.reset();
  std::vector<SFogVolume>().swap(m_FogVolumes);
  std::vector<CCObject *>().swap(m_Skinned);
  std::vector<const CCObject *>().swap(m_WaveOwners);
  std::vector<SWaveValue>().swap(m_WaveValues);
  CCObject::m_Waves.Free();
  CCObject::m_ObjMatrices.clear();
  CCObject::m_ObjMatrices.shrink();
}

void CScene::SSceneSlot::ClearItems()
{
  Items.clear();
  for (std::vector<SRenderItem> &l : Lists)
    l.clear();
  Sprites.clear();
  SpriteVerts.clear();
  SpriteIndices.clear();
}

void CScene::BeginFrame()
{
  if (m_nDrawing == 0)
  {
    // A scene left open (EF_StartEf without EF_EndEf3D) ends here.
    for (SSceneSlot &s : m_Slots)
      s.ClearItems();
    m_nDepth = 0;
    m_nOverflow = 0;
    if (g_pRenderer)
      g_pRenderer->m_nRecurseLevel = 0;
  }
  CheckNewFrame();
}

void CScene::StartEf()
{
  if (m_nDrawing == 0)
  {
    // A new main scene.
    CheckNewFrame();
    m_nDepth = 1;
    m_nOverflow = 0;
  }
  else
  {
    // A scene rendered from inside the one being drawn: a slot of its own.
    const int nDepth = std::max(m_nDepth, 1) + 1;
    if (nDepth > MAX_SCENE_DEPTH)
    {
      m_nOverflow++;
      return;
    }
    m_nDepth = nDepth;
  }
  SSceneSlot &s = Cur();
  s.ClearItems();
  s.Lights.clear();
  s.FakeLights.clear();
  BumpMatrixSerial();
  g_pRenderer->m_nRecurseLevel = m_nDepth;
}

void CScene::AddEf(int nFog, CRendElement *pRE, IShader *pEf, SRenderShaderResources *pRes, CCObject *pObj, int nTempl, IShader *pStateEf, int nSort)
{
  if (!pRE || !pEf || m_nOverflow)
    return;
  // Occlusion queries answer at once, also when their shader is not drawn.
  if (pRE->m_Type == eDATA_OcclusionQuery)
    pRE->mfPrepare();
  CShader *pSh = ResolveShader(pEf, nTempl);
  EDrawClass eDC = DrawClassOf(pSh, pRes);
  // The fog pass of a terrain sector (FOB_FOGPASS, the ID of the fog volume it is in): under the
  // ocean, whose volume has caustics, the caustics, and with the camera under the ocean's layer the
  // volume's fog over them as well (seen from above, the water lays it on); in the other volumes (a
  // swamp's fog) the volume's fog, as over the objects in them.
  bool bOceanFog = false;
  if (eDC == eDC_Terrain && pObj && (pObj->m_ObjFlags & FOB_FOGPASS))
  {
    const SFogVolume *pFV = GetFogVolume(nFog);
    if (pFV && pFV->bCaustics)
    {
      eDC = eDC_Caustics;
      bOceanFog = g_pRenderer && g_pRenderer->GetCamera().GetPos().z < pFV->fFogLayerZ;
    }
  }
  // The casters whose shadow maps the frame needs (also of the elements not drawn: the engine
  // names them with a shadow map element).
  if (g_pRenderer)
    g_pRenderer->NoteShadowCasters(pObj);
  if (eDC == eDC_NoDraw)
  {
    if (g_pRenderer && g_pRenderer->m_pFrameDump)
      fprintf(g_pRenderer->m_pFrameDump.get(), "not drawn: RE %d shader '%s' templ '%s'\n", (int)pRE->m_Type, pSh ? pSh->GetName() : "",
              pSh && pSh->GetTemplate(-1) ? pSh->GetTemplate(-1)->GetName() : "");
    return;
  }

  SRenderItem it;
  it.pRE = pRE;
  it.pObj = pObj ? pObj : m_pDefaultObject.get();
  it.pShader = pSh;
  it.pRes = pRes;
  it.pStateShader = pStateEf;
  it.nFog = nFog;
  it.nTempl = nTempl;
  it.eDrawClass = eDC;
  // d3d12_CascadeCull: a part of a casters' scene (the camera towards the sun, the live casters) that no slice of the
  // sun's cascades takes, while nothing else reads that scene (no rays): not prepared, not listed (CascadeCullsItem
  // keeps a character's part, its box comes with its skinning).
  if (g_pRenderer && g_pRenderer->m_bCascadeCull && !bOceanFog && g_pRenderer->CascadeCullsItem(it))
    return;
  if (nSort)
    it.nSort = nSort;
  else
  {
    int nShSort = (int)pSh->GetSort();
    if (!nShSort && pSh != pEf)
      nShSort = (int)pEf->GetSort();
    // As SShaderItem::GetSort: an opacity below 1 sorts an opaque shader with the blended ones.
    if (pRes && pRes->m_Opacity != 1.0f && (nShSort & ~EFSLIST_MASK) <= eS_Opaque)
      nShSort = eS_Banner | (nShSort & EFSLIST_MASK);
    it.nSort = nShSort;
  }
  // r_NoDrawNear: the first person weapon and arms (everything sorted eS_Nearest, the muzzle flash with FOB_NEAREST
  // alone) are left out, as the original leaves them out. The engine draws them at the player's eyes: from a
  // fly-through's camera they hang there in the world (Fort's Zodiac0 carries Jack, his arms and his gun over the boat).
  if (((it.pObj->m_ObjFlags & FOB_NEAREST) || SortGroup(it.nSort) == eS_Nearest) && g_pRenderer && g_pRenderer->IsNoDrawNear())
  {
    if (g_pRenderer->m_pFrameDump)
      fprintf(g_pRenderer->m_pFrameDump.get(), "not drawn (r_NoDrawNear): the first person's RE %d shader '%s'\n", (int)pRE->m_Type,
              pSh ? pSh->GetName() : "");
    return;
  }
  it.bFade = IsFadeItem(it);
  it.eList = ChooseList(it);

  SSceneSlot &s = Cur();
  it.nOrder = (int)s.Items.size();
  s.Items.push_back(it);
  m_nFrameItems++;
  if (bOceanFog)
  {
    it.eDrawClass = eDC_Terrain;
    it.eList = ChooseList(it);
    it.nOrder = (int)s.Items.size();
    s.Items.push_back(it);
    m_nFrameItems++;
    return;
  }
  // The objects in the ocean (its plants, rocks, the floor beyond the terrain) come once, with the
  // ocean's fog ID and no fog pass of their own: with the camera under the ocean's layer, the
  // volume's fog over them as well.
  const bool bGeometry = eDC == eDC_Opaque || eDC == eDC_AlphaTest || eDC == eDC_AlphaTestVColor || eDC == eDC_VColor ||
                         eDC == eDC_AlphaBlend || eDC == eDC_WaterBottom;
  if (bGeometry && pRE->m_Type == eDATA_OcLeaf && PassOrder(it) == 0)
  {
    const SFogVolume *pFV = GetFogVolume(nFog);
    if (pFV && pFV->bCaustics && g_pRenderer && g_pRenderer->GetCamera().GetPos().z < pFV->fFogLayerZ)
    {
      it.bFogPass = true;
      it.nOrder = (int)s.Items.size();
      s.Items.push_back(it);
      m_nFrameItems++;
    }
  }
}

int CScene::PrepareItems(SSceneSlot &Slot)
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  // Items added from inside these calls (none expected) are not drawn: indices, no iterators.
  const size_t nItems = Slot.Items.size();

  // The video buffers first: CheckUpdate makes them on the first draw.
  for (size_t i = 0; i < nItems; i++)
  {
    const SRenderItem it = Slot.Items[i];
    it.pRE->mfPrepare();
    it.pRE->mfCheckUpdate(VertexFormatOf(it), CheckUpdateFlagsOf(it));
  }

  // Then the characters' skinned vertices, once per object: the engine writes them into the
  // video buffers (IRenderer::UpdateBuffer) from inside ProcessSkinning.
  m_Skinned.clear();
  for (size_t i = 0; i < nItems; i++)
  {
    const SRenderItem it = Slot.Items[i];
    IDeformableRenderMesh *pMesh = it.pObj->m_pCharInstance;
    if (!pMesh || std::find(m_Skinned.begin(), m_Skinned.end(), it.pObj) != m_Skinned.end())
      continue;
    m_Skinned.push_back(it.pObj);
    pMesh->ProcessSkinning(it.pObj->GetTranslation(), it.pObj->m_Matrix, it.nTempl, -1, false);
  }

  // The distances. (The original also derives each object's VP and inverse matrices here; nothing reads
  // them: the draws take m_Matrix and the camera's, and CCObject::GetVPMatrix / GetInvMatrix derive them
  // on demand.)
  for (size_t i = 0; i < nItems; i++)
  {
    SRenderItem &it = Slot.Items[i];
    it.fDistance = sqrtf(std::max(0.0f, it.pRE->mfDistanceToCameraSquared(*it.pObj)));
    // The particles' and the sprites' objects are at the world's origin, a world space part's at the level's: their own.
    it.fObjectDistance = g_pRenderer && OriginByGeometry(it)
                           ? (it.pObj->GetTranslation() - g_pRenderer->m_Camera.GetPos()).GetLength()
                           : it.fDistance;
  }
  return (int)nItems;
}

void CScene::BuildLists(SSceneSlot &Slot, int nItems, bool bSort)
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  for (std::vector<SRenderItem> &l : Slot.Lists)
    l.clear();
  // The caustics go with the terrain: in its list and sort group (all its sectors share them).
  int nTerrainSort = -1;
  for (int i = 0; i < nItems && nTerrainSort < 0; i++)
    if (Slot.Items[i].eDrawClass == eDC_Terrain)
      nTerrainSort = Slot.Items[i].nSort;
  // A surface drawn with its light map (FOB_ZPASS) comes once more without it for a light baked into
  // that light map (DLF_LM) that casts shadow volumes: the same part at the same place, no flags,
  // that light alone in m_DynLMMask, no ambient (Training's tunnel under the ruins: the walls and
  // pipes near the lamp above it). The original draws such a copy only where the light's shadow
  // volumes left the stencil set, darkening the light map's light there (DESTCOLOR ZERO, stencil not
  // equal 0: 80 draws of 80 copies in that frame); lit by its light as a surface without a light map
  // it would cover the light map with black away from the light. No shadow volumes here: the copy is
  // not drawn.
  std::vector<uint64> &LightMapped = m_LightMappedParts;
  LightMapped.clear();
  for (int i = 0; i < nItems; i++)
  {
    SRenderItem &it = Slot.Items[i];
    it.bBakedLightCopy = false;
    if (it.pRE->m_Type == eDATA_OcLeaf && (it.pObj->m_ObjFlags & FOB_ZPASS) && it.pObj->m_nLMId > 0)
      LightMapped.push_back(PartKey(it));
  }
  if (!LightMapped.empty())
  {
    std::sort(LightMapped.begin(), LightMapped.end());
    for (int i = 0; i < nItems; i++)
    {
      SRenderItem &it = Slot.Items[i];
      const CCObject *pObj = it.pObj;
      if (it.pRE->m_Type != eDATA_OcLeaf || (pObj->m_ObjFlags & (FOB_ZPASS | FOB_LIGHTPASS)) || pObj->m_nLMId > 0 || !pObj->m_DynLMMask)
        continue;
      bool bBaked = true;
      for (uint32 l = 0; l < 32 && bBaked; l++)
      {
        if (pObj->m_DynLMMask & (1u << l))
          bBaked = l < Slot.Lights.size() && Slot.Lights[l] && (Slot.Lights[l]->m_Flags & DLF_LM);
      }
      it.bBakedLightCopy = bBaked && std::binary_search(LightMapped.begin(), LightMapped.end(), PartKey(it));
    }
  }

  I3DEngine *p3DEngine = iSystem ? iSystem->GetI3DEngine() : nullptr;
  const float fWaterZ = p3DEngine ? p3DEngine->GetWaterLevel() : -FLT_MAX;
  const bool bUnderWater = g_pRenderer && g_pRenderer->GetCamera().GetPos().z < fWaterZ;
  for (int i = 0; i < nItems; i++)
  {
    SRenderItem &it = Slot.Items[i];
    if (it.eDrawClass == eDC_Caustics)
    {
      if (nTerrainSort < 0)
        continue;
      it.nSort = nTerrainSort;
      it.eList = ChooseList(it);
    }
    it.nSortKey = MakeSortKey(it, fWaterZ, bUnderWater);
    Slot.Lists[it.eList].push_back(it);
  }
  if (!bSort)
    return;
  for (std::vector<SRenderItem> &l : Slot.Lists)
  {
    // Stable: equal keys keep the order of EF_AddEf (shadow volumes between their stencil clears).
    std::stable_sort(l.begin(), l.end(), [](const SRenderItem &a, const SRenderItem &b) { return a.nSortKey < b.nSortKey; });
  }
}

void CScene::EndEf3D(int nFlags)
{
  if (m_nOverflow)
  {
    m_nOverflow--;
    return;
  }
  SSceneSlot &s = Cur();
  m_nDrawing++;
  if (g_pRenderer)
    g_pRenderer->m_nRecurseLevel = std::max(m_nDepth, 1);
  if (m_nDrawing == 1)
  {
    if (g_pRenderer->m_nFrameID != m_nWaveFrame)
    {
      m_nWaveFrame = g_pRenderer->m_nFrameID;
      m_fWaveTimeBefore = m_fWaveTime;
      m_fWaveTime = iTimer ? iTimer->GetCurrTime() : 0.0f;
    }
    UpdateScreenFx();
    // The scenes this one shows (the pictures of new far vegetation sprites, the shadow maps, the
    // environment cubes, the water reflection, a mirror's), rendered from here, nested in this one.
    g_pRenderer->GpuSection("sprites");
    g_pRenderer->BakeSprites();
    g_pRenderer->GpuSection("shadow maps");
    g_pRenderer->UpdateShadowMaps();
    // The view from under the ocean's surface (its caustics made with the waves), then the ocean's waves at the frame's
    // time first: the cubes and the reflection draw them too.
    g_pRenderer->UpdateUnderwater(s.Items);
    g_pRenderer->UpdateOcean(s.Items);
    g_pRenderer->UpdateWakes(s.Items);
    g_pRenderer->GpuSection("environment cubes");
    g_pRenderer->UpdateEnvCubes(s.Items);
    g_pRenderer->GpuSection("water reflection");
    g_pRenderer->UpdateWaterReflection(s.Items);
    g_pRenderer->GpuSection("mirror");
    g_pRenderer->UpdateMirror(s.Items);
  }

  const int nItems = PrepareItems(s);
  // The sun's cascades, after the main view's items are prepared: they cast too.
  if (m_nDrawing == 1)
  {
    g_pRenderer->GpuSection("sun shadows");
    g_pRenderer->UpdateShadowTint({ s.Items.data(), (size_t)nItems });
    g_pRenderer->UpdateSunCascades({ s.Items.data(), (size_t)nItems });
    g_pRenderer->UpdateRayBehind();
  }
  if (g_pRenderer->m_bRayBehindPass)
    g_pRenderer->NoteRayOffscreenItems({ s.Items.data(), (size_t)nItems });
  else if (g_pRenderer->m_bCascadePass)
    g_pRenderer->DrawCascadeCasters({ s.Items.data(), (size_t)nItems });
  else
  {
    BuildLists(s, nItems, (nFlags & SHDF_SORT) != 0);
    for (int l = 0; l < eRL_Num; l++)
    {
      std::vector<SRenderItem> &list = s.Lists[l];
      // The main view's ambient occlusion over what the opaque list drew (its ambient light with
      // d3d12_AOApply 1).
      // Its draws make the scene for rays (RayTracing.h), built before it is drawn: the GPU builds it
      // beside the list until a draw or pass that traces rays (those of the water) waits for it.
      if (l == eRL_Opaque)
      {
        // The main view's targets first: the ambient light's target and the passes over the depth
        // buffer take the scene's (with an upscaler or the path tracer, its scene targets).
        g_pRenderer->BeginScene3D();
        g_pRenderer->BeginAOTarget();
        if (m_nDrawing == 1)
        {
          // Traced in the lists: the water, and the reflections of cube maps by rays (WantsRaySurfaces) and
          // of the metals and smooth materials of the RayMaster maps (PbrReflects); the lamps' shadows by
          // rays where the scene has a light besides the sun (WantsRayLights).
          const bool bSurfaces = g_pRenderer->WantsRaySurfaces();
          const bool bLamps = g_pRenderer->WantsRayLights() &&
                              std::any_of(s.Lights.begin(), s.Lights.end(), [](const CDLight *pLight) { return !(pLight->m_Flags & DLF_SUN); });
          const std::vector<SRenderItem> &Blended = s.Lists[eRL_Blended];
          g_pRenderer->BuildRayScene({ list.data(), list.size() }, { Blended.data(), Blended.size() }, bLamps || std::any_of(s.Lists.begin(), s.Lists.end(), [&](const std::vector<SRenderItem> &Items)
            { return std::any_of(Items.begin(), Items.end(), [&](const SRenderItem &it)
              { return it.eDrawClass == eDC_Water || (bSurfaces && it.pShader && it.pShader->GetProps().eEnvMap != EEnvMap::None) ||
                       (bSurfaces && ReflectsByRays(it)); }); }));
          // The path tracer's lights of the frame.
          g_pRenderer->UpdatePathLights(s.Lights);
        }
      }
      // The path tracer's G-buffer, which the opaque list writes in its view (PathTrace.cpp).
      if (l == eRL_Opaque)
        g_pRenderer->BeginPathTargets();
      g_pRenderer->DrawItems(list.data(), (int)list.size(), l);
      if (l == eRL_Opaque)
      {
        g_pRenderer->EndPathTargets();
        g_pRenderer->DrawPathTrace();
        g_pRenderer->DrawAmbientOcclusion();
      }
    }
  }
  if (m_nDrawing == 1)
  {
    g_pRenderer->m_nFrameSunLights = g_pRenderer->m_nFrameDynLights = 0;
    for (const CDLight *pLight : s.Lights)
      ++(pLight->m_Flags & DLF_SUN ? g_pRenderer->m_nFrameSunLights : g_pRenderer->m_nFrameDynLights);
    g_pRenderer->EndMainScene();
    g_pRenderer->DrawPostAA();
    g_pRenderer->DrawScreenEffects();
    g_pRenderer->DrawAODebug();
    g_pRenderer->DrawRayDebug();
    g_pRenderer->DrawPathDebug();
    g_pRenderer->DrawShadowMapDebug();
    g_pRenderer->GpuSection("other");
    g_pRenderer->m_bUnderwater = g_pRenderer->m_bUnderLine = false;
  }

  m_nDrawing--;
  s.ClearItems();
  if (m_nDepth > 0)
    m_nDepth--;
  g_pRenderer->m_nRecurseLevel = m_nDepth;
  BumpMatrixSerial();
}

CCObject *CScene::AddSprite(int nShaderID, int nPts, const SColorVert *pVerts, CCObject *pObj, const byte *pInds, int nInds, int nFog)
{
  if (!pObj)
    pObj = GetTempObject();
  if (m_nOverflow || nPts < 3 || !pVerts)
    return pObj;

  SSceneSlot &s = Cur();
  const int nFirstVert = (int)s.SpriteVerts.size();
  // Sprites of one object, shader and fog volume in a row make one batch.
  SSceneSprite *pBatch = s.Sprites.empty() ? nullptr : &s.Sprites.back();
  if (!pBatch || pBatch->pObj != pObj || pBatch->nShaderID != nShaderID || pBatch->nFog != nFog ||
      pBatch->nVerts + nPts > 0xFFFF)
  {
    SSceneSprite sp;
    sp.nShaderID = nShaderID;
    sp.pObj = pObj;
    sp.nFog = nFog;
    sp.nFirstVert = nFirstVert;
    sp.nFirstIndex = (int)s.SpriteIndices.size();
    s.Sprites.push_back(sp);
    pBatch = &s.Sprites.back();
  }
  const int nBase = nFirstVert - pBatch->nFirstVert;
  s.SpriteVerts.insert(s.SpriteVerts.end(), pVerts, pVerts + nPts);
  if (pInds && nInds >= 3)
  {
    for (int i = 0; i < nInds - nInds % 3; i++)
      s.SpriteIndices.push_back((ushort)(nBase + std::min((int)pInds[i], nPts - 1)));
    pBatch->nIndices += nInds - nInds % 3;
  }
  else
  {
    // A fan: (0 1 2), (0 2 3), ...
    for (int i = 1; i + 1 < nPts; i++)
    {
      s.SpriteIndices.push_back((ushort)nBase);
      s.SpriteIndices.push_back((ushort)(nBase + i));
      s.SpriteIndices.push_back((ushort)(nBase + i + 1));
    }
    pBatch->nIndices += (nPts - 2) * 3;
  }
  pBatch->nVerts += nPts;
  return pObj;
}

//////////////////////////////////////////////////////////////////////////
// Lights

void CScene::AddLight(CDLight *pLight)
{
  if (!pLight)
    return;
  CheckCorona(pLight);
  SSceneSlot &s = Cur();
  if (pLight->m_Flags & DLF_FAKE)
  {
    pLight->m_Id = -1;
    if (std::find(s.FakeLights.begin(), s.FakeLights.end(), pLight) == s.FakeLights.end())
      s.FakeLights.push_back(pLight);
    return;
  }
  auto it = std::find(s.Lights.begin(), s.Lights.end(), pLight);
  if (it != s.Lights.end())
  {
    pLight->m_Id = (int)(it - s.Lights.begin());
    return;
  }
  pLight->m_Id = (int)s.Lights.size();
  s.Lights.push_back(pLight);
}

void CScene::ClearLights()
{
  SSceneSlot &s = Cur();
  s.Lights.clear();
  s.FakeLights.clear();
}

CDLight *CScene::GetLight(int n)
{
  const SSceneSlot &s = Cur();
  return n >= 0 && n < (int)s.Lights.size() ? s.Lights[n] : nullptr;
}

CDLight *CScene::GetSun() const
{
  const SSceneSlot &s = Cur();
  for (auto it = s.Lights.rbegin(); it != s.Lights.rend(); ++it)
  {
    if ((*it)->m_Flags & DLF_SUN)
      return *it;
  }
  return nullptr;
}

Vec3 CScene::GetSunDirection() const
{
  const CDLight *pSun = GetSun();
  if (!pSun)
    return Vec3(0, 0, 1);
  Vec3 v = pSun->m_Origin - (g_pRenderer ? g_pRenderer->m_Camera.GetPos() : Vec3(0, 0, 0));
  if (v.GetLengthSquared() < 1e-6f)
    v = pSun->m_Origin;
  if (v.GetLengthSquared() < 1e-12f)
    return Vec3(0, 0, 1);
  v.Normalize();
  return v;
}

CFColor CScene::GetSunColor() const
{
  const CDLight *pSun = GetSun();
  return pSun ? pSun->m_Color : CFColor(0, 0, 0, 1);
}

void CScene::CheckCorona(CDLight *pLight)
{
  // A light with a corona (or a beam) gets an object of the renderer the first time it comes:
  // m_pObject[1][0], kept while the engine passes the same light; RemovePermanent frees it.
  if (pLight->m_fCoronaScale <= 0 || !pLight->m_pShader)
    return;
  CCObject *pObj = pLight->m_pObject[1][0];
  bool bNew = false;
  if (pObj && IsRemovedPermanent(pObj))
  {
    pObj = GetPermanentObject(pObj->m_Id);    // handed out again: starts anew
    bNew = true;
  }
  if (!pObj)
  {
    pObj = GetPermanentObject(-1);
    pLight->m_pObject[1][0] = pObj;
    bNew = true;
  }
  if (bNew)
  {
    bool bFlare = false;
    CRendElement *pFirst = nullptr;
    if (TArray<CRendElement *> *pREs = pLight->m_pShader->GetREs())
    {
      for (int i = 0; i < pREs->Num(); i++)
      {
        CRendElement *pRE = (*pREs)[i];
        if (!pRE)
          continue;
        if (!pFirst)
          pFirst = pRE;
        if (pRE->m_Type == eDATA_Flare)
          bFlare = true;
      }
    }
    pObj->m_ObjFlags = FOB_TRANS_MASK | FOB_BENDED | (bFlare ? FOB_HASALPHA : 0);
    if (!bFlare)
      pObj->m_RE = pFirst;
    pObj->m_Color = CFColor(pLight->m_Color.r, pLight->m_Color.g, pLight->m_Color.b, 0);
  }
  // Tested and drawn at the light's position.
  pObj->m_Matrix.SetIdentity();
  pObj->m_Matrix.SetTranslationOLD(pLight->m_Origin);
  pObj->m_Color.r = pLight->m_Color.r;
  pObj->m_Color.g = pLight->m_Color.g;
  pObj->m_Color.b = pLight->m_Color.b;
}

void CScene::GetLightAxes(const CDLight *pLight, Vec3 &vForward, Vec3 &vUp, Vec3 &vRight)
{
  // R = Rz(z) * Ry(y) * Rx(x), right-handed rotations about the world axes (column vectors),
  // angles in degrees.
  constexpr float fDegToRad = std::numbers::pi_v<float> / 180.0f;
  const float ax = pLight->m_ProjAngles.x * fDegToRad;
  const float ay = pLight->m_ProjAngles.y * fDegToRad;
  const float az = pLight->m_ProjAngles.z * fDegToRad;
  const float cx = cosf(ax), sx = sinf(ax);
  const float cy = cosf(ay), sy = sinf(ay);
  const float cz = cosf(az), sz = sinf(az);
  const float R[3][3] =
  {
    { cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx },
    { sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx },
    { -sy,     cy * sx,                cy * cx },
  };
  // The basis: forward R (1,0,0), up R (0,1,0), right R (0,0,1) = forward x up.
  vForward = Vec3(R[0][0], R[1][0], R[2][0]);
  vUp = Vec3(R[0][1], R[1][1], R[2][1]);
  vRight = Vec3(R[0][2], R[1][2], R[2][2]);
}

bool CScene::UpdateLight(CDLight *pLight)
{
  // Always false: the engine adds (EF_ADDDlight) only the lights for which this returns false.
  if (!pLight || !(pLight->m_Flags & DLF_PROJECT))
    return false;

  Vec3 F, U, V;
  GetLightAxes(pLight, F, U, V);
  pLight->m_Orientation.m_vForward = F;
  pLight->m_Orientation.m_vUp = U;
  pLight->m_Orientation.m_vRight = V;

  // The texture matrix (p * M) takes a world point p to the cube lookup vector
  // (F.d, s U.d, s V.d), d = p - m_Origin, s = 1 / tan(m_fLightFrustumAngle).
  constexpr float fDegToRad = std::numbers::pi_v<float> / 180.0f;
  const float fAngle = std::clamp(pLight->m_fLightFrustumAngle, 0.01f, 179.99f) * fDegToRad;
  const float s = cosf(fAngle) / sinf(fAngle);
  const Vec3 sU = U * s;
  const Vec3 sV = V * s;
  const Vec3 &o = pLight->m_Origin;
  Matrix44 &M = pLight->m_TextureMatrix;
  M(0, 0) = F.x;  M(0, 1) = sU.x; M(0, 2) = sV.x; M(0, 3) = 0;
  M(1, 0) = F.y;  M(1, 1) = sU.y; M(1, 2) = sV.y; M(1, 3) = 0;
  M(2, 0) = F.z;  M(2, 1) = sU.z; M(2, 2) = sV.z; M(2, 3) = 0;
  M(3, 0) = -(F | o);
  M(3, 1) = -(sU | o);
  M(3, 2) = -(sV | o);
  M(3, 3) = 1;
  return false;
}

//////////////////////////////////////////////////////////////////////////
// Fog volumes

int CScene::RegisterFogVolume(float fMaxFogDist, float fFogLayerZ, const CFColor &Color, int nIndex, bool bCaustics)
{
  if (nIndex <= 0)
  {
    m_FogVolumes.emplace_back();
    nIndex = (int)m_FogVolumes.size();
  }
  else if (nIndex > (int)m_FogVolumes.size())
    m_FogVolumes.resize(nIndex);
  SFogVolume &fv = m_FogVolumes[nIndex - 1];
  fv.fMaxFogDist = fMaxFogDist;
  fv.fFogLayerZ = fFogLayerZ;
  fv.Color = Color;
  fv.bCaustics = bCaustics;
  return nIndex;
}

const SFogVolume *CScene::GetFogVolume(int nId) const
{
  if (nId <= 0 || nId > (int)m_FogVolumes.size())
    return nullptr;
  return &m_FogVolumes[nId - 1];
}

const SFogVolume *CScene::GetOceanFogVolume() const
{
  for (const SFogVolume &fv : m_FogVolumes)
    if (fv.bCaustics)
      return &fv;
  return nullptr;
}

int CScene::WaterFogVolume(const SRenderItem &Water) const
{
  if (!Water.pRE || m_FogVolumes.empty())
    return 0;
  Vec3 a, b;
  Water.pRE->mfGetBBox(a, b);
  const float vMin[3] = { a.x, a.y, a.z }, vMax[3] = { b.x, b.y, b.z };
  FogVolume::CWaterVolumePick Pick(vMin, vMax, Water.pObj->m_Matrix.data);
  for (const SRenderItem &it : Cur().Items)
    if (const SFogVolume *pFV = GetFogVolume(it.nFog))
    {
      const Vec3 p = it.pObj->GetTranslation();
      Pick.Add(it.nFog, pFV->fFogLayerZ, pFV->bCaustics, p.x, p.y);
    }
  return Pick.Best();
}

//////////////////////////////////////////////////////////////////////////
// IRenderer

bool CD3D12Renderer::EF_PrecacheResource(CDLight *pLS, float fDist, float fTimeToReady, int Flags)
{
  return true;
}

void CD3D12Renderer::EF_EnableHeatVision(bool bEnable)
{
  m_bHeatVision = bEnable;
}

bool CD3D12Renderer::EF_GetHeatVision()
{
  return m_bHeatVision;
}

void CD3D12Renderer::EF_AddPolyToScene3D(int Ef, int numPts, SColorVert *verts, CCObject *obj, int nFogID)
{
  // Not drawn by this renderer.
}

CCObject *CD3D12Renderer::EF_AddSpriteToScene(int Ef, int numPts, SColorVert *verts, CCObject *obj, byte *inds, int ninds, int nFogID)
{
  if (!m_pScene)
    return obj;
  return m_pScene->AddSprite(Ef, numPts, verts, obj, inds, ninds, nFogID);
}

void CD3D12Renderer::EF_AddSplash(Vec3 Pos, eSplashType eST, float fForce, int Id)
{
  // No splashes.
}

CRendElement *CD3D12Renderer::EF_CreateRE(EDataType edt)
{
  return RE_Create(edt);
}

void CD3D12Renderer::EF_StartEf()
{
  if (m_pScene)
    m_pScene->StartEf();
}

CCObject *CD3D12Renderer::EF_GetObject(bool bTemp, int num)
{
  if (!m_pScene)
    return nullptr;
  return bTemp ? m_pScene->GetTempObject() : m_pScene->GetPermanentObject(num);
}

void CD3D12Renderer::EF_AddEf(int NumFog, CRendElement *re, IShader *ef, SRenderShaderResources *sr, CCObject *obj, int nTempl, IShader *efState, int nSort)
{
  if (m_pScene)
    m_pScene->AddEf(NumFog, re, ef, sr, obj, nTempl, efState, nSort);
}

void CD3D12Renderer::EF_EndEf3D(int nFlags)
{
  if (!m_pScene)
    return;
  const int nSavedFlags = m_nSceneFlags;
  m_nSceneFlags = nFlags;
  {
    double fMs = 0;
    const bool bOuter = !m_pScene->IsDrawing();
    SCpuTime Time(bOuter ? m_fFrameEndEf3DMs : fMs);
    m_pScene->EndEf3D(nFlags);
  }
  m_nSceneFlags = nSavedFlags;
}

bool CD3D12Renderer::EF_IsFakeDLight(CDLight *Source)
{
  return Source && (Source->m_Flags & DLF_FAKE) != 0;
}

void CD3D12Renderer::EF_ADDDlight(CDLight *Source)
{
  if (m_pScene)
    m_pScene->AddLight(Source);
}

void CD3D12Renderer::EF_ClearLightsList()
{
  if (m_pScene)
    m_pScene->ClearLights();
}

bool CD3D12Renderer::EF_UpdateDLight(CDLight *pDL)
{
  return CScene::UpdateLight(pDL);
}

void CD3D12Renderer::EF_SetWorldColor(float r, float g, float b, float a)
{
  m_WorldColor[0] = r;
  m_WorldColor[1] = g;
  m_WorldColor[2] = b;
  m_WorldColor[3] = a;
}

int CD3D12Renderer::EF_RegisterFogVolume(float fMaxFogDist, float fFogLayerZ, CFColor color, int nIndex, bool bCaustics)
{
  if (!m_pScene)
    return 0;
  return m_pScene->RegisterFogVolume(fMaxFogDist, fFogLayerZ, color, nIndex, bCaustics);
}
