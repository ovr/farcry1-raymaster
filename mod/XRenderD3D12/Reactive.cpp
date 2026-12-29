// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Reactive.cpp
//	Description: The reactive mask of an upscaler that takes one (AMD FSR
//	3.1; d3d12_UpscaleReactive). The blended surfaces (particles, fire,
//	flashes) write no motion vectors, so the history drags them along with
//	what is behind them. The scene is kept as it is before the frame's
//	first particles; what changed in it since is the mask, the water aside,
//	which writes its own motion (Shaders/Reactive.hlsl). A frame without
//	particles has none and costs nothing.
//
//////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include "Renderer.h"
#include "D3D12Device.h"
#include "D3D12Compute.h"
#include "D3D12Descriptors.h"
#include "D3D12Upload.h"

namespace
{
constexpr int TABLE = CD3D12Compute::COMPUTE_SRVS + CD3D12Compute::COMPUTE_UAVS;
constexpr D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

bool CD3D12Renderer::EnsureReactiveTargets()
{
  SReactiveState &r = m_Reactive;
  ID3D12Resource *pColor = m_pDevice->GetSceneColor(), *pDepth = m_pDevice->GetUpscaleDepth();
  if (r.pColor && r.pSceneColor.Get() == pColor && r.pSceneDepth.Get() == pDepth)
    return true;
  ReleaseReactive();
  if (!pColor || !pDepth || !m_pCompute || !m_pCompute->HasKernel(eD3D12K_Reactive) || !m_pUpload || !m_pDescriptors)
    return false;
  const int w = m_pDevice->GetSceneWidth(), h = m_pDevice->GetSceneHeight();
  const DXGI_FORMAT ColorFormat = pColor->GetDesc().Format, DepthFormat = pDepth->GetDesc().Format;
  r.pColor = m_pUpload->CreateComputeTarget(w, h, 1, ColorFormat, L"reactive mask: the opaque scene");
  r.pDepth = m_pUpload->CreateComputeTarget(w, h, 1, DepthFormat, L"reactive mask: its depth");
  r.pMask = m_pUpload->CreateComputeTarget(w, h, 1, DXGI_FORMAT_R8_UNORM, L"reactive mask");
  r.nTable = m_pDescriptors->AllocRange(TABLE);
  if (!r.pColor || !r.pDepth || !r.pMask || r.nTable < 0)
  {
    ReleaseReactive();
    return false;
  }
  r.pSceneColor = pColor;
  r.pSceneDepth = pDepth;
  for (CD3D12Texture *pTex : { r.pColor, r.pDepth, r.pMask })
    m_pDevice->TrackState(pTex->m_pResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  const auto SRV = [&](int i, ID3D12Resource *p, DXGI_FORMAT Format)
  {
    D3D12_SHADER_RESOURCE_VIEW_DESC Desc = {};
    Desc.Format = Format;
    Desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    Desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    Desc.Texture2D.MipLevels = 1;
    m_pDescriptors->WriteSRV(r.nTable + i, p, &Desc);
  };
  SRV(0, pColor, ColorFormat);
  SRV(1, r.pColor->m_pResource, ColorFormat);
  SRV(2, pDepth, DepthFormat);
  SRV(3, r.pDepth->m_pResource, DepthFormat);
  for (int i = 0; i < CD3D12Compute::COMPUTE_UAVS; i++)
  {
    D3D12_UNORDERED_ACCESS_VIEW_DESC Desc = {};
    Desc.Format = DXGI_FORMAT_R8_UNORM;
    Desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    m_pDescriptors->WriteUAV(r.nTable + CD3D12Compute::COMPUTE_SRVS + i, i ? nullptr : r.pMask->m_pResource, &Desc);
  }
  return true;
}

void CD3D12Renderer::KeepSceneForReactive()
{
  SReactiveState &r = m_Reactive;
  if (!m_bUpscaling || !m_pUpscaler || r.nFrame == m_nFrames || !m_pDevice->IsSceneBound())
    return;
  if (CV_d3d12_UpscaleReactive <= 0 || !m_pUpscaler->TakesReactive())
  {
    ReleaseReactive();
    return;
  }
  if (!EnsureReactiveTargets())
    return;
  ID3D12Resource *pColor = m_pDevice->GetSceneColor(), *pDepth = m_pDevice->GetUpscaleDepth();
  for (ID3D12Resource *p : { pColor, pDepth })
    m_pDevice->Require(p, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (CD3D12Texture *p : { r.pColor, r.pDepth })
    m_pDevice->Require(p->m_pResource, D3D12_RESOURCE_STATE_COPY_DEST);
  m_pDevice->FlushBarriers();
  ID3D12GraphicsCommandList *pList = m_pDevice->GetCmdList();
  pList->CopyResource(r.pColor->m_pResource, pColor); // barriers flushed
  pList->CopyResource(r.pDepth->m_pResource, pDepth); // barriers flushed
  for (ID3D12Resource *p : { pColor, pDepth })
    m_pDevice->Require(p, D3D12_RESOURCE_STATE_RENDER_TARGET);
  for (CD3D12Texture *p : { r.pColor, r.pDepth })
    m_pDevice->Require(p->m_pResource, READ);
  r.nFrame = m_nFrames;
}

ID3D12Resource *CD3D12Renderer::MakeReactiveMask()
{
  SReactiveState &r = m_Reactive;
  if (r.nFrame != m_nFrames || !r.pMask || r.pSceneColor.Get() != m_pDevice->GetSceneColor())
    return nullptr;
  const SD3D12FrameAlloc CB = m_pUpload->AllocFrame(256, 256);
  if (!CB.IsOk())
    return nullptr;
  memset(CB.pCPU, 0, 256);
  m_pDevice->Require(r.pSceneColor.Get(), READ);
  m_pDevice->Require(r.pSceneDepth.Get(), READ);
  m_pDevice->Require(r.pMask->m_pResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  m_pCompute->Dispatch(m_pDevice->GetCmdList(), eD3D12K_Reactive, CB.nGPU, r.nTable, r.nTable + CD3D12Compute::COMPUTE_SRVS,
                       (UINT)(m_pDevice->GetSceneWidth() + 7) / 8, (UINT)(m_pDevice->GetSceneHeight() + 7) / 8);
  m_pDevice->Require(r.pMask->m_pResource, READ);
  if (m_pFrameDump)
    fprintf(m_pFrameDump.get(), "upscaler: the reactive mask of what changed since the first particles (d3d12_UpscaleReactive)\n");
  return r.pMask->m_pResource;
}

void CD3D12Renderer::ReleaseReactive()
{
  SReactiveState &r = m_Reactive;
  if (r.nTable < 0 && !r.pColor && !r.pDepth && !r.pMask)
    return;
  if (m_pUpload)
    for (CD3D12Texture **pp : { &r.pColor, &r.pDepth, &r.pMask })
      m_pUpload->ReleaseTexture(*pp);
  if (m_pDescriptors && r.nTable >= 0)
    m_pDescriptors->FreeRange(r.nTable, TABLE);
  r = SReactiveState();
}
