// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: RayTracing.cpp
//	Description: The scene for rays (RayTracing.h) and what the renderer
//	does with it: the capture of the main view's opaque list and the builds
//	before it is drawn (CScene::EndEf3D) and the debug view d3d12_RTDebug.
//
//	The builds of a frame, before its opaque list, in a list of the compute
//	queue (d3d12_RTAsync) or in its command list: the missing BLAS (each
//	with a scratch range of its own), a UAV barrier, the TLAS (its instances
//	in per frame memory, its scratch at the start of the same buffer), a UAV
//	barrier. The draws and passes that read the TLAS get it from
//	CD3D12Renderer::UseRayScene, which makes the frame's list wait for them.
//
//////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include <algorithm>
#include <bit>
#include "Renderer.h"
#include "D3D12Device.h"
#include "D3D12Descriptors.h"
#include "D3D12Upload.h"
#include "D3D12Pipeline.h"
#include "RayTracing.h"
#include "Scene.h"
#include "Wind.h"
#include "Shaders/RayConstants.h"

using Microsoft::WRL::ComPtr;

namespace
{
  constexpr uint64 AS_ALIGN = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
  constexpr uint64 BUFFER_ALIGN = 64 * 1024;
  constexpr uint64 POOL_SIZE = 64ull << 20;                   //!< the static BLAS' pools
  //! The frame slots' buffers start this big (made in the first frame with rays, while a level loads) and
  //! grow to the next power of two: a new buffer holds its frame up 0.5-1 ms however small, and the
  //! scene's first look at a new place needed up to 7.2 MB of scratch, 1.6 MB of frame BLAS and 1.3 MB of
  //! TLAS in the sweeps (each slot growing on its own, by a quarter at a time, 6-8 new buffers a level).
  constexpr uint64 MIN_SCRATCH = 16ull << 20;
  constexpr uint64 MIN_FRAME_BLAS = 4ull << 20;
  constexpr uint64 MIN_TLAS = 4ull << 20;
  constexpr uint32 MAX_STATIC_BUILD_TRIANGLES = 1u << 20;     //!< the new static BLAS of a frame (one bigger alone)
  constexpr uint32 MAX_FRAME_TRIANGLES = 2u << 20;            //!< the BLAS of a frame
  constexpr int EVICT_FRAMES = 300;                           //!< a static BLAS not used for so many frames goes

  constexpr uint64 AlignUp(uint64 n, uint64 nAlign)
  {
    return (n + nAlign - 1) / nAlign * nAlign;
  }

  bool IsNoRaysEnv()
  {
    char szValue[16];
    const DWORD nLen = GetEnvironmentVariableA("XRENDERD3D12_NORT", szValue, sizeof(szValue));
    return nLen && nLen < sizeof(szValue) && strcmp(szValue, "0") != 0;
  }

  //! The formats with the position at offset 0 as three floats (not the pre-transformed one, nor the
  //! extra streams').
  bool HasWorldPosition(int nFormat)
  {
    return nFormat > 0 && nFormat < VERTEX_FORMAT_NUMS && nFormat != VERTEX_FORMAT_TRP3F_COL4UB_TEX2F && nFormat != VERTEX_FORMAT_T3F_B3F_N3F &&
           nFormat != VERTEX_FORMAT_TEX2F;
  }

  void Set4(float v[4], float x, float y, float z, float w)
  {
    v[0] = x; v[1] = y; v[2] = z; v[3] = w;
  }

  const float s_FullScreen[3][3] = { { -1, -1, 0 }, { -1, 3, 0 }, { 3, -1, 0 } };

  //! A hash of whole 64 bit words: MurmurHash3's mixing of each word and its final mix (a
  //! multiply a word on the chain, where a hash of the bytes takes one a byte).
  class CWordHash
  {
  public:
    template <class T> void Add(const T &Data)
    {
      static_assert(sizeof(T) % 8 == 0 && std::is_trivially_copyable_v<T>, "hashed as whole words");
      const uint8 *p = (const uint8 *)&Data;
      for (size_t i = 0; i < sizeof(T); i += 8)
      {
        uint64 k;
        memcpy(&k, p + i, 8);
        k *= 0x87c37b91114253d5ull;
        k = _rotl64(k, 31);
        k *= 0x4cf5ad432745937full;
        m_nHash ^= k;
        m_nHash = _rotl64(m_nHash, 27) * 5 + 0x52dce729;
      }
    }
    uint64 Get() const
    {
      uint64 h = m_nHash;
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      h ^= h >> 33;
      h *= 0xc4ceb9fe1a85ec53ull;
      h ^= h >> 33;
      return h;
    }

  private:
    uint64 m_nHash = 0;
  };
}

size_t CD3D12RayScene::SBlasKeyHash::operator()(const SBlasKey &Key) const
{
  static_assert(sizeof(SBlasKey) == 48, "SBlasKey is hashed and compared as bytes");
  CWordHash Hash;
  Hash.Add(Key);
  return (size_t)Hash.Get();
}

CD3D12RayScene::CD3D12RayScene() = default;

CD3D12RayScene::~CD3D12RayScene()
{
  Shutdown();
}

bool CD3D12RayScene::Init(ID3D12Device *pDevice)
{
  Shutdown();
  if (IsNoRaysEnv())
  {
    iLog->Log("XRenderD3D12: no rays (XRENDERD3D12_NORT)");
    return false;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 Options5 = {};
  if (FAILED(pDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &Options5, sizeof(Options5))) ||
      Options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
  {
    iLog->Log("XRenderD3D12: no rays: the device has ray tracing tier %d (1.1 needed)", (int)Options5.RaytracingTier);
    return false;
  }
  D3D12_FEATURE_DATA_SHADER_MODEL Model = { D3D_SHADER_MODEL_6_5 };
  if (FAILED(pDevice->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &Model, sizeof(Model))) || Model.HighestShaderModel < D3D_SHADER_MODEL_6_5)
  {
    iLog->Log("XRenderD3D12: no rays: the device has shader model 0x%x (6.5 needed)", (unsigned)Model.HighestShaderModel);
    return false;
  }
  ComPtr<ID3D12Device5> pDevice5;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&pDevice5))))
  {
    iLog->Log("XRenderD3D12: no rays: no ID3D12Device5");
    return false;
  }
  m_pDevice5 = std::move(pDevice5);
  iLog->Log("XRenderD3D12: rays: ray tracing tier %d, shader model 0x%x", (int)Options5.RaytracingTier, (unsigned)Model.HighestShaderModel);
  return true;
}

void CD3D12RayScene::Shutdown()
{
  m_bCapturing = false;
  m_bCapturingReflection = false;
  m_Draws.clear();
  m_ReflectionDraws.clear();
  m_Static.clear();
  m_nStaticBytes = 0;
  ReleasePools(false);
  for (SFrameSlot &Slot : m_Slots)
    Slot = SFrameSlot();
  m_nBuiltFrame = -1;
  m_nInstances = 0;
  m_pDevice5.Reset();
}

void CD3D12RayScene::Release()
{
  bool bHeld = !m_Pools.empty() || !m_ReflectionDraws.empty();
  for (const SFrameSlot &Slot : m_Slots)
    bHeld = bHeld || Slot.Scratch.pBuffer || Slot.Blas.pBuffer || Slot.Tlas.pBuffer;
  if (!bHeld || !g_pRenderer->m_pDevice)
    return;
  CD3D12Device &Device = *g_pRenderer->m_pDevice;
  ReleasePools(true);
  for (SFrameSlot &Slot : m_Slots)
  {
    for (SSlotBuffer *pBuf : { &Slot.Scratch, &Slot.Blas, &Slot.Tlas })
      Device.DeferredRelease(pBuf->pBuffer);
    Slot = SFrameSlot();
  }
  m_Static.clear();
  m_nStaticBytes = 0;
  m_Draws.clear();
  m_ReflectionDraws.clear();
  m_nBuiltFrame = -1;
  m_nInstances = 0;
}

//////////////////////////////////////////////////////////////////////////
// Capture

void CD3D12RayScene::BeginCapture(const Matrix44 &ViewProj, const Vec3 &vCamera)
{
  m_Draws.clear();
  m_nSkippedTransform = 0;
  m_ViewProj = ViewProj;
  m_vCamera = vCamera;
  m_nFrame++;
  m_bCapturing = m_pDevice5 != nullptr;
  SetCaptureSource(SOURCE_VIEW);
  SetCaptureLive(false);
}

void CD3D12RayScene::BeginReflectionCapture(const Matrix44 &ViewProj)
{
  m_ReflectionDraws.clear();
  m_ReflectionViewProj = ViewProj;
  m_bCapturingReflection = m_pDevice5 != nullptr;
}

void CD3D12RayScene::GetTextureSlots(const SRayInstance &Inst, uint32 Slots[4])
{
  Slots[0] = Inst.nMaterial[2];
  Slots[1] = Inst.nMaterial[3];
  Slots[2] = Inst.nMaterial2[2];
  Slots[3] = Inst.nMaterial2[3];
}

bool CD3D12RayScene::IsAlive(const SDraw &d)
{
  // Its textures: a slot given back may hold another view by now.
  uint32 Slots[4];
  GetTextureSlots(d.Inst, Slots);
  for (int i = 0; i < 4; i++)
  {
    if (g_pRenderer->m_pDescriptors->GetGeneration((int)Slots[i]) != d.nTexGeneration[i])
      return false;
  }
  const CD3D12Upload &Upload = *g_pRenderer->m_pUpload;
  const CD3D12Buffer *pVB = Upload.FindBuffer(d.Geom.Triangles.VertexBuffer.StartAddress);
  if (!pVB || pVB->m_nId != d.Key.nVBId || pVB->m_nVersion != d.Key.nVBVersion)
    return false;
  if (d.Key.nIBId)
  {
    const CD3D12Buffer *pIB = Upload.FindBuffer(d.Geom.Triangles.IndexBuffer);
    if (!pIB || pIB->m_nId != d.Key.nIBId || pIB->m_nVersion != d.Key.nIBVersion)
      return false;
  }
  if (d.nTexCoord1)
  {
    const CD3D12Buffer *pTC = Upload.FindBuffer(d.nTexCoord1);
    if (!pTC || pTC->m_nId != d.nTexCoord1Id)
      return false;
  }
  return true;
}

uint64 CD3D12RayScene::DrawHash(const SDraw &d)
{
  // The static buffers by id and version (Key), per frame memory by address (the triangles' desc).
  static_assert(sizeof(D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC) == 48, "the triangles' desc is hashed as bytes");
  CWordHash Hash;
  Hash.Add(d.Key);
  Hash.Add(d.Geom.Triangles);
  Hash.Add(d.Transform);
  return Hash.Get();
}

bool CD3D12RayScene::InsertSeen(uint64 nHash)
{
  nHash += !nHash;
  const size_t nMask = m_Seen.size() - 1;
  for (size_t i = (size_t)nHash & nMask;; i = (i + 1) & nMask)
  {
    if (m_Seen[i] == nHash)
      return false;
    if (!m_Seen[i])
    {
      m_Seen[i] = nHash;
      return true;
    }
  }
}

void CD3D12RayScene::CaptureDraw(const SPipelineKey &Key, const SDrawConstants &dc, D3D_PRIMITIVE_TOPOLOGY eTopology, const D3D12_VERTEX_BUFFER_VIEW &VB,
  const D3D12_INDEX_BUFFER_VIEW *pIB, uint32 nCount, uint32 nFirst, int nBaseVertex, const D3D12_VERTEX_BUFFER_VIEW *pTexCoord1)
{
  // The opaque surfaces: the general program writing the depth, not blended, not a pass over others
  // (those with the same geometry go in Build, a depth bias is a decal on a surface).
  if (Key.nProgram != eD3D12P_General || eTopology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST || Key.bWireframe || Key.nTarget != 0 ||
      Key.bDepthBias)
    return;
  if (!(Key.nState & GS_DEPTHWRITE) || (Key.nState & (GS_BLSRC_MASK | GS_BLDST_MASK | GS_NODEPTHTEST | GS_NOCOLMASK)))
    return;
  if ((dc.nFlags & (DF_SCREEN_POS | DF_DETAIL_LAYER | DF_SHADOW_PASS)) || !HasWorldPosition(Key.nVertexFormat))
    return;
  const uint32 nStride = VB.StrideInBytes;
  if (nStride < 12 || !VB.BufferLocation)
    return;

  // Its mWorld must be the object's: times the camera's it is the draw's mWorldViewProj.
  const bool bReflection = m_bCapturingReflection;
  const float *w = dc.mWorld, *vp = bReflection ? m_ReflectionViewProj.data : m_ViewProj.data, *wvp = dc.mWorldViewProj;
  const bool bWind = Wind::IsPacked(w);
  if (!bWind && (w[3] != 0 || w[7] != 0 || w[15] != 1))
  {
    m_nSkippedTransform += bReflection ? 0 : 1;
    return;
  }
  float fMax = 0;
  for (int i = 0; i < 16; i++)
    fMax = std::max(fMax, fabsf(wvp[i]));
  for (int r = 0; r < 4; r++)
  {
    for (int c = 0; c < 4; c++)
    {
      const float f = w[r * 4] * vp[c] + w[r * 4 + 1] * vp[4 + c] + w[r * 4 + 2] * vp[8 + c] + (r == 3 ? vp[12 + c] : 0);
      if (fabsf(f - wvp[r * 4 + c]) > 1e-3f * fMax + 1e-5f)
      {
        m_nSkippedTransform += bReflection ? 0 : 1;
        return;
      }
    }
  }

  SDraw d = {};
  D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC &Tri = d.Geom.Triangles;
  const bool bAlphaTest = (dc.nFlags & DF_ALPHATEST) != 0;
  d.Geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
  d.Geom.Flags = bAlphaTest ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  Tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
  Tri.VertexBuffer.StrideInBytes = nStride;
  const uint32 nAll = VB.SizeInBytes / nStride;
  if (pIB)
  {
    const uint32 nIndexSize = pIB->Format == DXGI_FORMAT_R32_UINT ? 4 : 2;
    if (nBaseVertex < 0 || (uint32)nBaseVertex >= nAll || (uint64)(nFirst + nCount) * nIndexSize > pIB->SizeInBytes)
      return;
    Tri.VertexBuffer.StartAddress = VB.BufferLocation + (uint64)nBaseVertex * nStride;
    Tri.VertexCount = nAll - (uint32)nBaseVertex;
    Tri.IndexFormat = nIndexSize == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    Tri.IndexBuffer = pIB->BufferLocation + (uint64)nFirst * nIndexSize;
    Tri.IndexCount = nCount - nCount % 3;
    if (!Tri.IndexCount)
      return;
  }
  else
  {
    if ((uint64)nFirst + nCount > nAll)
      return;
    Tri.VertexBuffer.StartAddress = VB.BufferLocation + (uint64)nFirst * nStride;
    Tri.VertexCount = nCount - nCount % 3;
    Tri.IndexFormat = DXGI_FORMAT_UNKNOWN;
    if (!Tri.VertexCount)
      return;
  }

  // Static: the vertices and the indices in static buffers, whole.
  CD3D12Upload &Upload = *g_pRenderer->m_pUpload;
  const CD3D12Buffer *pVBuf = Upload.FindBuffer(Tri.VertexBuffer.StartAddress);
  const CD3D12Buffer *pIBuf = pIB ? Upload.FindBuffer(Tri.IndexBuffer) : nullptr;
  const uint64 nVBOffset = pVBuf ? Tri.VertexBuffer.StartAddress - pVBuf->m_nGPU : 0;
  if (pVBuf)
  {
    // The build reads the position (12 bytes) of every vertex: the last one's must be in the buffer. A
    // view longer than its buffer has vertices no index uses.
    const uint64 nFit = pVBuf->m_nSize >= nVBOffset + 12 ? (pVBuf->m_nSize - nVBOffset - 12) / nStride + 1 : 0;
    if (Tri.VertexCount > nFit)
    {
      if (!pIB || !nFit)
        return;
      Tri.VertexCount = (UINT)nFit;
    }
  }
  bool bStatic = pVBuf && (!pIB || pIBuf);
  if (bStatic)
  {
    const uint64 nIBOffset = pIBuf ? Tri.IndexBuffer - pIBuf->m_nGPU : 0;
    const uint32 nIndexSize = Tri.IndexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
    bStatic = !pIBuf || nIBOffset + (uint64)Tri.IndexCount * nIndexSize <= pIBuf->m_nSize;
    d.Key.nVBId = pVBuf->m_nId;
    d.Key.nVBVersion = pVBuf->m_nVersion;
    d.Key.nVBOffset = (uint32)nVBOffset;
    d.Key.nIBId = pIBuf ? pIBuf->m_nId : 0;
    d.Key.nIBVersion = pIBuf ? pIBuf->m_nVersion : 0;
    d.Key.nIBOffset = (uint32)nIBOffset;
    d.Key.nVertices = Tri.VertexCount;
    d.Key.nIndices = Tri.IndexCount;
    d.Key.nStride = nStride;
    d.Key.nFlags = (uint32)d.Geom.Flags;
  }
  // The second stream (lightmap coordinates, two floats a vertex, as the shaders read them); the
  // reflection's draws are kept for later frames, so all of theirs must be static.
  if (pTexCoord1 && pTexCoord1->BufferLocation && pTexCoord1->StrideInBytes == 8)
  {
    d.nTexCoord1 = pTexCoord1->BufferLocation + (uint64)(pIB ? (uint32)nBaseVertex : nFirst) * 8;
    const CD3D12Buffer *pTC = Upload.FindBuffer(d.nTexCoord1);
    d.nTexCoord1Id = pTC ? pTC->m_nId : 0;
  }
  if (bReflection && (!bStatic || (d.nTexCoord1 && !d.nTexCoord1Id)))
    return;
  d.nKind = (uint8)((bStatic ? XR_RAY_STATIC : XR_RAY_DYNAMIC) | (bAlphaTest ? XR_RAY_ALPHATEST : 0));
  FillInstance(d.Inst, Key, dc, Tri, d.nTexCoord1);
  if (m_bCaptureMaterial)
  {
    memcpy(d.Inst.vAlbedo, m_vCaptureAlbedo, sizeof(d.Inst.vAlbedo));
    memcpy(d.Inst.vSpecular, m_vCaptureSpecular, sizeof(d.Inst.vSpecular));
    d.Inst.nPath[0] = m_nCaptureMaterial;
    d.Inst.nPath[1] = m_nCaptureAmbient;
  }
  else
    DefaultMaterial(d.Inst, dc);
  // The mesh, for d3d12_RTDebug 1's colours: the static buffers and the part of them it is, this frame's memory by its
  // counts alone (in other pages each frame).
  {
    const uint64 Mesh[4] = { d.Key.nVBId, d.Key.nIBId, ((uint64)d.Key.nVBOffset << 32) | d.Key.nIBOffset,
                             ((uint64)Tri.VertexCount << 40) ^ ((uint64)Tri.IndexCount << 8) ^ nStride };
    CWordHash Hash;
    Hash.Add(Mesh);
    const uint64 n = Hash.Get();
    d.Inst.nPath[2] = (uint32)(n ^ (n >> 32));
  }
  d.bTerrain = d.Inst.nPath[0] == XR_PT_MAT_TERRAIN;
  uint32 Slots[4];
  GetTextureSlots(d.Inst, Slots);
  for (int i = 0; i < 4; i++)
    d.nTexGeneration[i] = g_pRenderer->m_pDescriptors->GetGeneration((int)Slots[i]);
  // The instance's transform: object to world for column vectors, mWorld's for row vectors transposed.
  for (int r = 0; r < 3; r++)
  {
    for (int c = 0; c < 4; c++)
      d.Transform[r][c] = w[c * 4 + r];
  }
  d.nHash = DrawHash(d);
  // Bent after the hash: a plant kept from the last reflection is the same one, whatever the wind was then.
  for (int r = 0; r < 3 && bWind; r++)
    d.Transform[r][2] += d.Transform[r][0] * m_vCaptureShear[0] + d.Transform[r][1] * m_vCaptureShear[1];
  d.eSource = bReflection ? SOURCE_REFLECTION : m_eCaptureSource;
  d.bLive = !bReflection && m_bCaptureLive;
  d.bSky = m_bCaptureMaterial && m_bCaptureSky;
  (bReflection ? m_ReflectionDraws : m_Draws).push_back(d);
}

void CD3D12RayScene::FillInstance(SRayInstance &Inst, const SPipelineKey &Key, const SDrawConstants &dc, const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC &Tri,
  D3D12_GPU_VIRTUAL_ADDRESS nTexCoord1)
{
  CD3D12Upload &Upload = *g_pRenderer->m_pUpload;
  Inst = {};
  uint64 nOffset = 0;
  const int nVB = Upload.GetRawSRV(Tri.VertexBuffer.StartAddress, nOffset);
  Inst.nGeom[0] = nVB >= 0 ? (uint32)nVB : XR_RAY_NONE;
  Inst.nGeom[1] = (uint32)nOffset;
  Inst.nGeom[2] = XR_RAY_NONE;
  if (Tri.IndexFormat != DXGI_FORMAT_UNKNOWN)
  {
    const int nIB = Upload.GetRawSRV(Tri.IndexBuffer, nOffset);
    // Without its indices nothing of it can be read.
    if (nIB < 0)
      Inst.nGeom[0] = XR_RAY_NONE;
    Inst.nGeom[2] = (uint32)nIB;
    Inst.nGeom[3] = (uint32)nOffset;
  }
  Inst.nLayout[0] = (uint32)Tri.VertexBuffer.StrideInBytes | (Tri.IndexFormat == DXGI_FORMAT_R32_UINT ? XR_RAY_INDEX32 : 0);
  int nNormal, nColor0, nTex0, nTex1;
  CD3D12Pipeline::GetVertexAttributes(Key.nVertexFormat, nNormal, nColor0, nTex0, nTex1);
  const auto Byte = [](int n) { return n >= 0 && n < 255 ? (uint32)n : 0xffu; };
  Inst.nLayout[1] = Byte(nNormal) | Byte(nColor0) << 8 | Byte(nTex0) << 16 | Byte(nTex1) << 24;
  Inst.nLayout[2] = XR_RAY_NONE;
  // The second stream (lightmap coordinates): its vertices as the first stream's.
  if (nTexCoord1)
  {
    const int nTC = Upload.GetRawSRV(nTexCoord1, nOffset);
    if (nTC >= 0)
    {
      Inst.nLayout[2] = (uint32)nTC;
      Inst.nLayout[3] = (uint32)nOffset;
    }
  }
  Inst.nMaterial[0] = dc.nFlags;
  Inst.nMaterial[1] = dc.nFlags2;
  Inst.nMaterial[2] = dc.nTex0;
  Inst.nMaterial[3] = dc.nTex1;
  Inst.nMaterial2[0] = dc.nSamplers;
  memcpy(&Inst.nMaterial2[1], &dc.fAlphaRef, sizeof(float));
  Inst.nMaterial2[2] = dc.nTex4;
  Inst.nMaterial2[3] = dc.nTex2;
  memcpy(Inst.vColor, dc.vColor, sizeof(Inst.vColor));
  memcpy(Inst.vAmbient, dc.vAmbient, sizeof(Inst.vAmbient));
  memcpy(Inst.vTexGenU, dc.vTexGenU, sizeof(Inst.vTexGenU));
  memcpy(Inst.vTexGenV, dc.vTexGenV, sizeof(Inst.vTexGenV));
  memcpy(Inst.vTexMat0, dc.vTexMat0, sizeof(Inst.vTexMat0));
  memcpy(Inst.vTexMat1, dc.vTexMat1, sizeof(Inst.vTexMat1));
  memcpy(Inst.vAddColor, dc.vAddColor, sizeof(Inst.vAddColor));
}

void CD3D12RayScene::DefaultMaterial(SRayInstance &Inst, const SDrawConstants &dc)
{
  memcpy(Inst.vAlbedo, dc.vColor, sizeof(Inst.vAlbedo));
  memset(Inst.vSpecular, 0, sizeof(Inst.vSpecular));
  Inst.nPath[0] = (dc.nFlags & DF_VCOLOR_X2) ? XR_PT_VEGETATION_MATERIAL(dc.nFlags) : (dc.nFlags & (DF_LIGHTING | DF_TEX1_LIGHTMAP)) ? XR_PT_MAT_LIT : XR_PT_MAT_UNLIT;
  float vAmbient[3];
  PathAmbient(dc, vAmbient);
  Inst.nPath[1] = Inst.nPath[0] == XR_PT_MAT_UNLIT ? 0 : PathPackAmbient(vAmbient);
}

uint32 CD3D12RayScene::PathPackAmbient(const float vAmbient[3])
{
  uint32 n = 0;
  for (int c = 0; c < 3; c++)
    n |= (uint32)std::lround(std::clamp(vAmbient[c] * 0.5f, 0.0f, 1.0f) * 255) << (8 * c);
  return n;
}

void CD3D12RayScene::PathAmbient(const SDrawConstants &dc, float vAmbient[3])
{
  const float fScale = (dc.nFlags & DF_LIGHTING) && !(dc.nFlags & DF_TEX1_LIGHTMAP) && dc.vAmbient[3] > 0 ? 2 / dc.vAmbient[3] : 1;
  for (int c = 0; c < 3; c++)
    vAmbient[c] = dc.vAmbient[c] * fScale;
}

void CD3D12RayScene::SetCaptureMaterial(uint32 nMaterial, const float vAlbedo[4], const float vSpecular[4], const float vAmbient[3], bool bSky)
{
  m_bCaptureMaterial = true;
  m_bCaptureSky = bSky;
  m_nCaptureMaterial = nMaterial;
  m_nCaptureAmbient = PathPackAmbient(vAmbient);
  memcpy(m_vCaptureAlbedo, vAlbedo, sizeof(m_vCaptureAlbedo));
  memcpy(m_vCaptureSpecular, vSpecular, sizeof(m_vCaptureSpecular));
}

//////////////////////////////////////////////////////////////////////////
// Memory

CD3D12Resource CD3D12RayScene::CreateBuffer(uint64 nSize, D3D12_RESOURCE_STATES State, const wchar_t *szName)
{
  const D3D12_RESOURCE_DESC Desc = D3D12BufferDesc(nSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  // Placed: written whole by the builds before any read.
  CD3D12Resource pBuffer;
  const HRESULT hr = g_pRenderer->m_pDevice->CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, State, nullptr, ED3D12Memory::Placed, szName, pBuffer);
  if (FAILED(hr))
  {
    iLog->LogError("XRenderD3D12: CreateResource (ray scene, %llu bytes) failed (0x%08X)", (unsigned long long)nSize, (unsigned)hr);
    return {};
  }
  return pBuffer;
}

bool CD3D12RayScene::Reserve(SSlotBuffer &Buf, uint64 nSize, D3D12_RESOURCE_STATES State, const wchar_t *szName)
{
  if (Buf.pBuffer && nSize <= Buf.nSize)
    return true;
  const uint64 nNew = AlignUp(std::bit_ceil(nSize), BUFFER_ALIGN);
  CD3D12Resource pBuffer = CreateBuffer(nNew, State, szName);
  if (!pBuffer)
    return false;
  g_pRenderer->m_pDevice->DeferredRelease(Buf.pBuffer);
  Buf.pBuffer = std::move(pBuffer);
  Buf.nSize = nNew;
  return true;
}

bool CD3D12RayScene::AllocPool(uint64 nSize, SPoolRange &Out)
{
  nSize = AlignUp(nSize, AS_ALIGN);
  D3D12MA::VIRTUAL_ALLOCATION_DESC Desc = {};
  Desc.Size = nSize;
  Desc.Alignment = AS_ALIGN;
  const auto Place = [&](size_t i)
  {
    SPool &Pool = *m_Pools[i];
    if (!Pool.pBuffer || FAILED(Pool.pBlock->Allocate(&Desc, &Out.Alloc, &Out.nOffset)))
      return false;
    Out.nPool = (int)i;
    Out.nSize = nSize;
    return true;
  };
  for (size_t i = 0; i < m_Pools.size(); i++)
  {
    if (Place(i))
      return true;
  }
  // A new pool, where one was released or at the end.
  const uint64 nPoolSize = std::max(POOL_SIZE, AlignUp(nSize, BUFFER_ALIGN));
  D3D12MA::VIRTUAL_BLOCK_DESC BlockDesc = {};
  BlockDesc.Size = nPoolSize;
  Microsoft::WRL::ComPtr<D3D12MA::VirtualBlock> pBlock;
  if (FAILED(D3D12MA::CreateVirtualBlock(&BlockDesc, &pBlock)))
    return false;
  CD3D12Resource pBuffer = CreateBuffer(nPoolSize, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"XRenderD3D12 ray scene BLAS");
  if (!pBuffer)
    return false;
  size_t nPool = 0;
  while (nPool < m_Pools.size() && m_Pools[nPool]->pBuffer)
    nPool++;
  if (nPool == m_Pools.size())
    m_Pools.push_back(std::make_unique<SPool>());
  SPool &Pool = *m_Pools[nPool];
  Pool.pBuffer = std::move(pBuffer);
  Pool.pBlock = std::move(pBlock);
  Pool.nSize = nPoolSize;
  return Place(nPool);
}

void CD3D12RayScene::FreePool(const SPoolRange &Range)
{
  if (Range.nPool >= 0)
    m_PendingFree.emplace_back(Range, g_pRenderer->m_pDevice->GetFrameFence());
}

void CD3D12RayScene::CollectPools()
{
  const uint64 nCompleted = g_pRenderer->m_pDevice->GetCompletedFence();
  size_t nKept = 0;
  for (size_t i = 0; i < m_PendingFree.size(); i++)
  {
    const SPoolRange &Range = m_PendingFree[i].first;
    if (m_PendingFree[i].second > nCompleted)
    {
      m_PendingFree[nKept++] = m_PendingFree[i];
      continue;
    }
    m_Pools[Range.nPool]->pBlock->FreeAllocation(Range.Alloc);
  }
  m_PendingFree.resize(nKept);
  // An empty pool goes (the first one stays).
  for (size_t i = 1; i < m_Pools.size(); i++)
  {
    SPool &Pool = *m_Pools[i];
    if (Pool.pBuffer && Pool.pBlock->IsEmpty())
    {
      g_pRenderer->m_pDevice->DeferredRelease(Pool.pBuffer);
      Pool.pBlock.Reset();
      Pool.nSize = 0;
    }
  }
}

void CD3D12RayScene::ReleasePools(bool bDefer)
{
  for (const auto &p : m_Pools)
  {
    if (p->pBlock)
      p->pBlock->Clear();
    if (bDefer)
      g_pRenderer->m_pDevice->DeferredRelease(p->pBuffer);
  }
  m_Pools.clear();
  m_PendingFree.clear();
}

void CD3D12RayScene::Evict(uint64 nBudget)
{
  std::vector<std::pair<int, const SBlasKey *>> Candidates;
  for (auto it = m_Static.begin(); it != m_Static.end();)
  {
    SStaticBlas &Blas = it->second;
    if (m_nFrame - Blas.nLastFrame > EVICT_FRAMES)
    {
      FreePool(Blas.Mem);
      m_nStaticBytes -= std::min(m_nStaticBytes, Blas.Mem.nSize);
      it = m_Static.erase(it);
      continue;
    }
    if (Blas.nLastFrame != m_nFrame && Blas.bBuilt)
      Candidates.emplace_back(Blas.nLastFrame, &it->first);
    ++it;
  }
  if (m_nStaticBytes <= nBudget)
    return;
  std::sort(Candidates.begin(), Candidates.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  // Erasing others keeps the keys the candidates point to (unordered_map keeps its nodes).
  for (size_t i = 0; i < Candidates.size() && m_nStaticBytes > nBudget; i++)
  {
    auto it = m_Static.find(*Candidates[i].second);
    FreePool(it->second.Mem);
    m_nStaticBytes -= std::min(m_nStaticBytes, it->second.Mem.nSize);
    m_Static.erase(it);
  }
}

//////////////////////////////////////////////////////////////////////////
// Builds

void CD3D12RayScene::Build(FILE *pDump, bool bTop)
{
  m_bCapturing = false;
  m_nBuiltFrame = -1;
  m_nInstances = 0;
  CD3D12Device &Device = *g_pRenderer->m_pDevice;
  if (!m_pDevice5 || !Device.IsInFrame())
    return;
  ComPtr<ID3D12GraphicsCommandList4> pList;
  if (FAILED(Device.GetCmdList()->QueryInterface(IID_PPV_ARGS(&pList))))
    return;
  CollectPools();
  const int nSlot = Device.GetFrameSlot();
  SFrameSlot &Slot = m_Slots[nSlot];
  for (SFrameSlot &Each : m_Slots)
  {
    Reserve(Each.Scratch, MIN_SCRATCH, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"XRenderD3D12 ray scene scratch");
    Reserve(Each.Blas, MIN_FRAME_BLAS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"XRenderD3D12 ray scene frame BLAS");
    Reserve(Each.Tlas, MIN_TLAS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"XRenderD3D12 ray scene TLAS");
  }

  // The kinds d3d12_RTMask has all of; of the draws with the same geometry and transform (passes over one
  // another, a part in the main view and in the sun's cascades) the first; then the water reflection's
  // draws the main view does not have, as long as their buffers and textures are there.
  const uint32 nKinds = (uint32)g_pRenderer->CV_d3d12_RTMask & 0xff;
  const size_t nCaptured = m_Draws.size();
  m_Seen.assign(std::bit_ceil(std::max<size_t>(64, (nCaptured + m_ReflectionDraws.size()) * 2)), 0);
  m_Draws.erase(std::remove_if(m_Draws.begin(), m_Draws.end(),
    [&](const SDraw &d) { return (d.nKind & ~nKinds) != 0 || !InsertSeen(d.nHash); }), m_Draws.end());
  const int nLeftOut = (int)(nCaptured - m_Draws.size());
  const int nOffscreen = (int)std::count_if(m_Draws.begin(), m_Draws.end(), [](const SDraw &d) { return d.eSource == SOURCE_OFFSCREEN; });
  int nReflection = 0;
  for (const SDraw &d : m_ReflectionDraws)
  {
    if (!(d.nKind & ~nKinds) && IsAlive(d) && InsertSeen(d.nHash))
    {
      m_Draws.push_back(d);
      nReflection++;
    }
  }

  // The BLAS to build: static ones in their pools, this frame's in the slot's buffer.
  struct SBuild
  {
    SDraw *pDraw;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS Flags;
    uint64 nScratch;              //!< offset in the slot's scratch
    uint64 nFrameOffset;          //!< this frame's: offset in the slot's BLAS buffer
    SStaticBlas *pStatic;         //!< a static one's entry
  };
  std::vector<SBuild> Builds;
  uint64 nScratch = 0, nFrameBlas = 0;
  uint32 nNewStaticTris = 0, nFrameTris = 0, nTris = 0;
  int nCached = 0, nNewStatic = 0, nFrame = 0, nWaiting = 0, nOver = 0;
  for (SDraw &d : m_Draws)
  {
    d.nBlas = 0;
    const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC &Tri = d.Geom.Triangles;
    const uint32 nTri = (Tri.IndexCount ? Tri.IndexCount : Tri.VertexCount) / 3;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS Inputs = {};
    Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    Inputs.NumDescs = 1;
    Inputs.pGeometryDescs = &d.Geom;
    if (d.nKind & XR_RAY_STATIC)
    {
      SStaticBlas &Blas = m_Static[d.Key];
      Blas.nLastFrame = m_nFrame;
      if (Blas.bBuilt)
      {
        d.nBlas = m_Pools[Blas.Mem.nPool]->pBuffer->GetGPUVirtualAddress() + Blas.Mem.nOffset;
        nCached++;
        nTris += nTri;
        continue;
      }
      if (nNewStaticTris && nNewStaticTris + nTri > MAX_STATIC_BUILD_TRIANGLES)
      {
        nWaiting++;
        continue;
      }
      Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Info = {};
      m_pDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &Info);
      if (!Info.ResultDataMaxSizeInBytes || !AllocPool(Info.ResultDataMaxSizeInBytes, Blas.Mem))
      {
        nWaiting++;
        continue;
      }
      m_nStaticBytes += Blas.Mem.nSize;
      Blas.nTriangles = nTri;
      Blas.bBuilt = true;
      d.nBlas = m_Pools[Blas.Mem.nPool]->pBuffer->GetGPUVirtualAddress() + Blas.Mem.nOffset;
      Builds.push_back({ &d, Inputs.Flags, nScratch, 0, &Blas });
      nScratch += AlignUp(Info.ScratchDataSizeInBytes, AS_ALIGN);
      nNewStaticTris += nTri;
      nNewStatic++;
    }
    else
    {
      if (!bTop)
        continue;
      if (nFrameTris + nTri > MAX_FRAME_TRIANGLES)
      {
        nOver++;
        continue;
      }
      Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Info = {};
      m_pDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&Inputs, &Info);
      if (!Info.ResultDataMaxSizeInBytes)
        continue;
      Builds.push_back({ &d, Inputs.Flags, nScratch, nFrameBlas, nullptr });
      nScratch += AlignUp(Info.ScratchDataSizeInBytes, AS_ALIGN);
      nFrameBlas += AlignUp(Info.ResultDataMaxSizeInBytes, AS_ALIGN);
      nFrameTris += nTri;
      nFrame++;
    }
    nTris += nTri;
  }
  const UINT nInstances =
    bTop ? (UINT)std::count_if(m_Draws.begin(), m_Draws.end(), [](const SDraw &d) { return d.nBlas != 0; }) + (UINT)nFrame : 0;

  // The TLAS, its scratch at the start of the slot's (after the barrier behind the BLAS).
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS TopInputs = {};
  TopInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  TopInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  TopInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  TopInputs.NumDescs = nInstances;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO TopInfo = {};
  if (nInstances)
    m_pDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&TopInputs, &TopInfo);
  const bool bWork = nInstances || !Builds.empty();
  const bool bMemory = bWork &&
    Reserve(Slot.Scratch, std::max(nScratch, AlignUp(TopInfo.ScratchDataSizeInBytes, AS_ALIGN)), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            L"XRenderD3D12 ray scene scratch") &&
    (!nFrameBlas || Reserve(Slot.Blas, nFrameBlas, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"XRenderD3D12 ray scene frame BLAS")) &&
    (!nInstances ||
     Reserve(Slot.Tlas, TopInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"XRenderD3D12 ray scene TLAS"));
  if (bWork && !bMemory)
  {
    // The static ones made ready above are not built: they wait.
    for (const SBuild &b : Builds)
    {
      if (!b.pStatic)
        continue;
      FreePool(b.pStatic->Mem);
      m_nStaticBytes -= std::min(m_nStaticBytes, b.pStatic->Mem.nSize);
      b.pStatic->Mem = SPoolRange();
      b.pStatic->bBuilt = false;
    }
    return;
  }

  const D3D12_GPU_VIRTUAL_ADDRESS nScratchGPU = bWork ? Slot.Scratch.pBuffer->GetGPUVirtualAddress() : 0;
  // On the compute queue: it reads the vertices and the indices only (uploaded, or written by the
  // CPU), the frame's list waits for it from here on.
  ID3D12GraphicsCommandList4 *pAsync = bWork && g_pRenderer->CV_d3d12_RTAsync ? Device.BeginAsyncCompute("ray scene (compute queue)") : nullptr;
  if (pAsync)
    pList = pAsync;
  // On the frame's list after what the device queued (the compute list's barriers are its own).
  const auto Barrier1 = [&](const D3D12_RESOURCE_BARRIER &b)
  {
    if (pAsync)
      pList->ResourceBarrier(1, &b);  // barriers flushed: the compute list's
    else
      Device.ResourceBarriers(1, &b);
  };
  if (!pAsync && !Builds.empty())
    Device.FlushBarriers();
  for (const SBuild &b : Builds)
  {
    if (!b.pStatic)
      b.pDraw->nBlas = Slot.Blas.pBuffer->GetGPUVirtualAddress() + b.nFrameOffset;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC Desc = {};
    Desc.DestAccelerationStructureData = b.pDraw->nBlas;
    Desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    Desc.Inputs.Flags = b.Flags;
    Desc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    Desc.Inputs.NumDescs = 1;
    Desc.Inputs.pGeometryDescs = &b.pDraw->Geom;
    Desc.ScratchAccelerationStructureData = nScratchGPU + b.nScratch;
    pList->BuildRaytracingAccelerationStructure(&Desc, 0, nullptr);  // barriers flushed
  }
  D3D12_RESOURCE_BARRIER Barrier = {};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  Barrier.UAV.pResource = nullptr;
  if (!Builds.empty())
    Barrier1(Barrier);

  // The TLAS, in a frame that traces rays.
  UINT nInstance = 0, nLive = 0;
  if (nInstances)
  {
    // The descriptions of the build and the shaders' records after them, in one piece: both or none.
    static_assert(D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT <= 256);
    const uint32 nDescBytes = (nInstances * (uint32)sizeof(D3D12_RAYTRACING_INSTANCE_DESC) + 255) & ~255u;
    const SD3D12FrameAlloc InstanceMem = g_pRenderer->m_pUpload->AllocFrame(nDescBytes + nInstances * (uint32)sizeof(SRayInstance), 256);
    D3D12_RAYTRACING_INSTANCE_DESC *pInstances = (D3D12_RAYTRACING_INSTANCE_DESC *)InstanceMem.pCPU;
    SRayInstance *pRayInstances = (SRayInstance *)(InstanceMem.pCPU + nDescBytes);
    for (const SDraw &d : m_Draws)
    {
      if (!d.nBlas || nInstance >= nInstances)
        continue;
      D3D12_RAYTRACING_INSTANCE_DESC Instance = {};
      memcpy(Instance.Transform, d.Transform, sizeof(Instance.Transform));
      Instance.InstanceID = nInstance;
      const uint32 nKinds = d.nKind | (d.bLive ? XR_RAY_LIVE : 0) | (d.bTerrain ? XR_RAY_TERRAIN : 0);
      // A piece of the sky: its mask that bit alone (the rays that pass it leave it out), its kinds kept.
      Instance.InstanceMask = d.bSky ? XR_RAY_SKY : nKinds;
      Instance.InstanceContributionToHitGroupIndex = nKinds | (d.bSky ? XR_RAY_SKY : 0);
      nLive += d.bLive ? 1 : 0;
      Instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
      Instance.AccelerationStructure = d.nBlas;
      pRayInstances[nInstance] = d.Inst;
      pInstances[nInstance++] = Instance;
    }
    TopInputs.NumDescs = nInstance;
    TopInputs.InstanceDescs = InstanceMem.nGPU;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC TopDesc = {};
    TopDesc.DestAccelerationStructureData = Slot.Tlas.pBuffer->GetGPUVirtualAddress();
    TopDesc.Inputs = TopInputs;
    TopDesc.ScratchAccelerationStructureData = nScratchGPU;
    // Without the memory of the instances no scene this frame (GetTLAS).
    if (InstanceMem.IsOk())
    {
      if (!pAsync)
        Device.FlushBarriers();
      pList->BuildRaytracingAccelerationStructure(&TopDesc, 0, nullptr);  // barriers flushed
      Barrier1(Barrier);
      m_nBuiltFrame = g_pRenderer->m_nFrames;
      m_nBuiltSlot = nSlot;
      m_nInstances = InstanceMem.nGPU + nDescBytes;
      m_nLiveInstances = nLive;
    }
  }
  m_nSceneInstances = nInstance;
  m_nSceneTriangles = nInstance ? nTris : 0;
  if (pAsync)
    Device.SubmitAsyncCompute();

  Evict((uint64)std::max(g_pRenderer->CV_d3d12_RTMemory, 16) << 20);
  if (pDump)
  {
    uint64 nPools = 0;
    for (const auto &p : m_Pools)
      nPools += p->nSize;
    fprintf(pDump,
      "ray scene: %s%u instances (%u of live casters) of %d draws (%d out of the main view from the sun's cascades and behind the camera, %d of the water "
      "reflection; %d left out "
      "by their transforms, %d by d3d12_RTMask or as passes over others), %u triangles; static BLAS %d kept, %d built (%u triangles), %d "
      "waiting; %d of this frame (%u triangles), %d over the limit; static BLAS %.1f MB (%d, pools %.1f MB), frame BLAS %.1f MB, TLAS "
      "%.1f KB, scratch %.1f MB\n",
      bTop ? "" : "no TLAS (nothing in the frame traces rays), ", nInstance, nLive, (int)m_Draws.size(), nOffscreen, nReflection, m_nSkippedTransform,
      nLeftOut, nTris, nCached, nNewStatic, nNewStaticTris, nWaiting, nFrame,
      nFrameTris, nOver,
      m_nStaticBytes / 1048576.0, (int)m_Static.size(), nPools / 1048576.0, nFrameBlas / 1048576.0, TopInfo.ResultDataMaxSizeInBytes / 1024.0,
      Slot.Scratch.nSize / 1048576.0);
  }
}

D3D12_GPU_VIRTUAL_ADDRESS CD3D12RayScene::GetTLAS() const
{
  // This frame's, though the fence may have moved on since (an upload or a readback waiting for the GPU).
  if (m_nBuiltFrame < 0 || m_nBuiltFrame != g_pRenderer->m_nFrames)
    return 0;
  const SSlotBuffer &Tlas = m_Slots[m_nBuiltSlot].Tlas;
  return Tlas.pBuffer ? Tlas.pBuffer->GetGPUVirtualAddress() : 0;
}

//////////////////////////////////////////////////////////////////////////
// The renderer's part

bool CD3D12Renderer::WantsRays() const
{
  return m_pRayScene && m_pRayScene->IsSupported() &&
         (CV_d3d12_RTDebug != 0 || CV_d3d12_RTReflections > 0 || WantsRaySun() || WantsRayAO() || WantsRayGI() || WantsRayLights() ||
          WantsPathTracing());
}

bool CD3D12Renderer::WantsRayLive() const
{
  // The sun's rays, and those of a reflection's or a bounce's hit towards it on a light map or the terrain (RayShade.hlsli).
  return WantsRaySun() || (CV_d3d12_RTShadows && WantsRays());
}

bool CD3D12Renderer::WantsRayLights() const
{
  return m_pRayScene && m_pRayScene->IsSupported() && CV_d3d12_RTLightShadows > 0;
}

bool CD3D12Renderer::WantsRaySurfaces() const
{
  return m_pRayScene && m_pRayScene->IsSupported() && CV_d3d12_RTReflections > 0 && CV_d3d12_RTReflectionSurfaces > 0;
}

bool CD3D12Renderer::WantsRayGI() const
{
  return m_pRayScene && m_pRayScene->IsSupported() && CV_d3d12_RTGI > 0 && CV_d3d12_AOApply != 0;
}

bool CD3D12Renderer::WantsRayAO() const
{
  if (!m_pRayScene || !m_pRayScene->IsSupported())
    return false;
  ICVar *pVar = m_pAOVar ? m_pAOVar : iConsole->GetCVar("d3d12_AO");
  const char *szName = pVar ? pVar->GetString() : nullptr;
  return szName && !_stricmp(szName, "rt");
}

void CD3D12Renderer::GetRayView(float vCameraPos[4], float vRayX[4], float vRayY[4], float vRayO[4]) const
{
  // The pixels' world positions from the view: its axes in the world (the columns of the view
  // matrix) and the projection's terms of x, y and w.
  const float *V = m_CameraView.data, *P = m_ProjMatrix.data;
  const Vec3 vRight(V[0], V[4], V[8]), vUp(V[1], V[5], V[9]), vAxis(V[2], V[6], V[10]);
  const float fW = P[11] != 0 ? P[11] : -1.0f;
  const Vec3 vX = vRight / P[0], vY = vUp / P[5];
  const Vec3 vO = vAxis / fW - vX * (P[8] / fW) - vY * (P[9] / fW);
  const Vec3 vCamera = m_Camera.GetPos();
  Set4(vCameraPos, vCamera.x, vCamera.y, vCamera.z, 1);
  Set4(vRayX, vX.x, vX.y, vX.z, 0);
  Set4(vRayY, vY.x, vY.y, vY.z, 0);
  Set4(vRayO, vO.x, vO.y, vO.z, 0);
}

uint32 CD3D12Renderer::RayMask() const
{
  // The terrain's bit is for the path tracer's rays over the terrain alone; the pieces of the sky are seen (not a kind:
  // their instances' masks have that bit alone).
  return ((uint32)CV_d3d12_RTMask & 0xff & ~(uint32)XR_RAY_TERRAIN) | XR_RAY_SKY | (CV_d3d12_RTShadows ? 0x100u : 0u);
}

void CD3D12Renderer::BuildRayScene(std::span<const SRenderItem> Opaque, std::span<const SRenderItem> Blended, bool bTraced)
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  if (!m_pRayScene)
    return;
  if (!WantsRays())
  {
    m_pRayScene->Release();
    return;
  }
  // One scene a frame: rebuilt for another top level view, it would change under the draws of the first.
  if (!IsAOView() || m_pRayScene->GetBuiltFrame() == m_nFrames)
    return;
  m_bRayTlas = bTraced || CV_d3d12_RTDebug != 0 || WantsRaySun() || WantsRayAO() || WantsRayGI() || WantsPathTracing();
  m_pRayScene->BeginCapture(m_CameraView * m_ProjMatrix, m_Camera.GetPos());
  // The list's draws as it will draw them, without their lights, before it is drawn.
  const float fDepthMin = m_fDepthMin, fDepthMax = m_fDepthMax;
  const bool bItemScissor = m_bItemScissor;
  const RECT ItemScissor = m_ItemScissor;
  m_bRayCaptureWalk = true;
  // The live casters' parts (the live set of the sun's cascades) as such.
  const bool bLiveParts = m_nRayOffscreenFrame == m_nFrames && !m_RayLiveParts.empty();
  auto Walk = [&](const SRenderItem &it)
  {
    if (bLiveParts)
      m_pRayScene->SetCaptureLive(m_RayLiveParts.count(PartKey(it)) != 0);
    DrawLeafItem(it);
  };
  for (const SRenderItem &it : Opaque)
  {
    if (!it.pRE)
      continue;
    if (it.pRE->m_Type == eDATA_FarTreeSprites)
    {
      m_pRayScene->SetCaptureLive(false);
      it.pRE->mfDraw(RE_ShaderArg(it.pShader), nullptr);
    }
    if (IsRayWalked(it))
      Walk(it);
  }
  // The objects fading in or out by their distance (drawn blended, after the water): in the scene as they were opaque.
  for (const SRenderItem &it : Blended)
  {
    if (it.bFade && IsRayWalked(it))
      Walk(it);
  }
  // The parts of the sun's cascades out of the main view (their objects are the frame's): set up as
  // the main view would draw them.
  if (WantsOffscreenRays() && m_nRayOffscreenFrame == m_nFrames && !m_RayOffscreenItems.empty())
  {
    std::unordered_set<uint64> Parts;
    Parts.reserve((Opaque.size() + m_RayOffscreenItems.size()) * 2);
    for (const SRenderItem &it : Opaque)
    {
      if (IsRayWalked(it))
        Parts.insert(PartKey(it));
    }
    for (const SRenderItem &it : Blended)
    {
      if (it.bFade && IsRayWalked(it))
        Parts.insert(PartKey(it));
    }
    m_pRayScene->SetCaptureSource(CD3D12RayScene::SOURCE_OFFSCREEN);
    for (const SRenderItem &it : m_RayOffscreenItems)
    {
      if (Parts.insert(PartKey(it)).second)
        Walk(it);
    }
  }
  m_RayOffscreenItems.clear();
  m_RayLiveParts.clear();
  m_bRayCaptureWalk = false;
  m_fDepthMin = fDepthMin;
  m_fDepthMax = fDepthMax;
  m_bItemScissor = bItemScissor;
  m_ItemScissor = ItemScissor;
  m_pRayScene->EndCapture();
  // The water reflection's draws while it is shown.
  if (!m_bReflectionValid)
    m_pRayScene->ClearReflection();
  // On the compute queue the frame's list waits for the builds where it uses them (UseRayScene).
  if (!CV_d3d12_RTAsync)
    GpuSection("ray scene");
  m_pRayScene->Build(m_pFrameDump.get(), m_bRayTlas);
}

bool CD3D12Renderer::IsRayWalked(const SRenderItem &it)
{
  if (!it.pRE || it.pRE->m_Type != eDATA_OcLeaf || !it.pObj || (it.pObj->m_ObjFlags & (FOB_NEAREST | FOB_LIGHTPASS)))
    return false;
  // The classes drawn with depth writes and no blending (the others CaptureDraw leaves out).
  switch (it.eDrawClass)
  {
  case eDC_Opaque:
  case eDC_AlphaTest:
  case eDC_VColor:
  case eDC_AlphaTestVColor:
  case eDC_Terrain:
  case eDC_WaterBottom:
    return true;
  default:
    return false;
  }
}

bool CD3D12Renderer::WantsOffscreenRays() const
{
  // 1: for what traces rays from the surfaces of the main view (not the water's reflection, which
  // sees what is in front of the camera and has the planar reflection's draws), the path tracer's
  // too.
  // The surfaces that reflect a cube map by rays, while there were some the frame before.
  const bool bSurfaces = WantsRaySurfaces() && m_nRaySurfaceFrame + 1 >= m_nFrames;
  // The lamps' shadows by rays, the same.
  const bool bLights = WantsRayLights() && m_nRayLightFrame + 1 >= m_nFrames;
  return WantsRays() && (CV_d3d12_RTOffscreen >= 2 ||
                         (CV_d3d12_RTOffscreen == 1 && (CV_d3d12_RTDebug != 0 || WantsRaySun() || WantsRayAO() || WantsRayGI() || bSurfaces || bLights ||
                                                        WantsPathTracing())));
}

void CD3D12Renderer::NoteRayOffscreenItems(std::span<const SRenderItem> Items)
{
  const bool bOffscreen = WantsOffscreenRays(), bLive = !m_bRayBehindPass && m_nCascadeSet == 1 && WantsRayLive();
  if (!bOffscreen && !bLive)
    return;
  if (m_nRayOffscreenFrame != m_nFrames)
  {
    m_RayOffscreenItems.clear();
    m_RayLiveParts.clear();
    m_nRayOffscreenFrame = m_nFrames;
  }
  for (const SRenderItem &it : Items)
  {
    if (!IsRayWalked(it))
      continue;
    if (bOffscreen)
      m_RayOffscreenItems.push_back(it);
    if (bLive)
      m_RayLiveParts.insert(PartKey(it));
  }
}

void CD3D12Renderer::NoteRayLiveParts(std::span<const SRenderItem> Items)
{
  if (m_bRayBehindPass || !WantsRayLive())
    return;
  if (m_nRayOffscreenFrame != m_nFrames)
  {
    m_RayOffscreenItems.clear();
    m_RayLiveParts.clear();
    m_nRayOffscreenFrame = m_nFrames;
  }
  for (const SRenderItem &it : Items)
  {
    if (IsRayWalked(it))
      m_RayLiveParts.insert(PartKey(it));
  }
}

D3D12_GPU_VIRTUAL_ADDRESS CD3D12Renderer::UseRayScene()
{
  const D3D12_GPU_VIRTUAL_ADDRESS nTlas = m_pRayScene ? m_pRayScene->GetTLAS() : 0;
  if (nTlas && m_pDevice)
    m_pDevice->WaitAsyncCompute();
  return nTlas;
}

void CD3D12Renderer::DrawRayDebug()
{
  if (!CV_d3d12_RTDebug || !m_pRayScene || !m_pRayScene->GetTLAS() || !m_pDevice || m_pDevice->IsOffscreen())
    return;
  // The rays of the main view's camera at the capture, over the whole back buffer.
  const int w = m_pDevice->GetWidth(), h = m_pDevice->GetHeight();
  int Viewport[4];
  memcpy(Viewport, m_Viewport, sizeof(Viewport));
  const bool bScissor = m_bScissor, bItemScissor = m_bItemScissor;
  m_Viewport[0] = m_Viewport[1] = 0;
  m_Viewport[2] = w;
  m_Viewport[3] = h;
  m_bScissor = m_bItemScissor = false;
  SPipelineKey Key = {};
  Key.nProgram = eD3D12P_RayDebug;
  Key.nState = GS_NODEPTHTEST;
  Key.nCull = R_CULL_NONE;
  SDrawConstants dc = DefaultDrawConstants();
  const Matrix44 ClipToWorld = GetInverted44(m_pRayScene->GetViewProj());
  memcpy(dc.mParams0, ClipToWorld.data, sizeof(dc.mParams0));
  Set4(dc.vParams0, 1.0f / w, 1.0f / h, (float)CV_d3d12_RTDebug, std::max(CV_d3d12_RTDistance, 1.0f));
  const Vec3 &vCamera = m_pRayScene->GetCamera();
  // d3d12_RTDebugSky 0: without the pieces of the sky, as the volumetric light's sun rays (Volumetric.cpp).
  const uint32 nMask = CV_d3d12_RTDebugSky > 0 ? RayMask() : RayMask() & ~(uint32)XR_RAY_SKY;
  Set4(dc.vParams1, vCamera.x, vCamera.y, vCamera.z, 0);
  memcpy(&dc.vParams1[3], &nMask, sizeof(nMask));
  // The path tracer's views: its shading (SPathShade, Shaders/PathShade.hlsli).
  if (WantsPathDebug())
  {
    SPathShadeParams P;
    GetPathShade(P);
    Set4(dc.vParams2, P.vSun[0], P.vSun[1], P.vSun[2], P.fLamps);
    Set4(dc.vParams3, P.fEmission, P.fDelight, P.fLightGap, P.fBakedFalloff);
    Set4(dc.vAmbient, P.vBakeLight[0], P.vBakeLight[1], P.vBakeLight[2], 0);
    dc.nTex2 = P.nLights;
  }
  else if (CV_d3d12_RTDebug == XR_RAY_DEBUG_SUN_WAY || CV_d3d12_RTDebug == XR_RAY_DEBUG_SUN_AIR)
  {
    // The sun as the volumetric light's rays take it (Volumetric.cpp): the scene's, indoors (where the frame has none and
    // its direction is straight up) the 3D engine's.
    Vec3 vSun(m_SunDir[0], m_SunDir[1], m_SunDir[2]);
    I3DEngine *p3D = iSystem ? iSystem->GetI3DEngine() : nullptr;
    if (!(m_pScene && m_pScene->GetSun()) && p3D)
    {
      const Vec3 vTo = p3D->GetSunPosition(true) - vCamera;
      if (vTo.GetLengthSquared() > 1e-6f)
        vSun = vTo;
    }
    const float fLen = vSun.GetLength();
    if (fLen > 0)
      vSun = vSun / fLen;
    Set4(dc.vParams2, vSun.x, vSun.y, vSun.z, 0);
  }
  DrawImmediate(Key, dc, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, VERTEX_FORMAT_P3F, s_FullScreen, 3);
  memcpy(m_Viewport, Viewport, sizeof(Viewport));
  m_bScissor = bScissor;
  m_bItemScissor = bItemScissor;
}
