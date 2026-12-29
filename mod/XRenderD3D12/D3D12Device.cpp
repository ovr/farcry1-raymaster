// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: D3D12Device.cpp
//	Description: The Direct3D 12 device, its queue, the swap chain and the
//	frames in flight.
//
//////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include "Renderer.h"
#include "D3D12Device.h"
#include "D3D12Upload.h"
#include "D3D12Descriptors.h"
#include "D3D12Pipeline.h"

#include <set>
#include <tuple>

namespace
{

//! The scene targets outside BeginScene .. EndScene: read by an upscaler's compute or pixel shaders.
constexpr D3D12_RESOURCE_STATES SCENE_READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

//! d3d12_BarrierCheck's census: a number of a resource's own (its private data, given the first time the census sees
//! it), so a resource made at the address of one released before is not taken for it.
uint64 BarrierCensusIdentity(ID3D12Resource *pRes)
{
  static const GUID ID = { 0x20199cee, 0xbe1e, 0x4988, { 0x92, 0x4d, 0x1e, 0x1e, 0x43, 0xbe, 0x84, 0xc6 } };
  static uint64 s_nNext = 1;
  uint64 n = 0;
  UINT nSize = sizeof(n);
  if (SUCCEEDED(pRes->GetPrivateData(ID, &nSize, &n)) && nSize == sizeof(n))
    return n;
  n = s_nNext++;
  pRes->SetPrivateData(ID, sizeof(n), &n);
  return n;
}

//! The CPU's clock in milliseconds.
double NowMs()
{
  static const double fMsPerTick = []
  {
    LARGE_INTEGER Frequency;
    QueryPerformanceFrequency(&Frequency);
    return 1000.0 / (double)Frequency.QuadPart;
  }();
  LARGE_INTEGER Now;
  QueryPerformanceCounter(&Now);
  return (double)Now.QuadPart * fMsPerTick;
}

//! Logs a failed call; true if hr failed.
bool Failed(HRESULT hr, const char *szWhat)
{
  if (SUCCEEDED(hr))
    return false;
  if (iLog)
    iLog->LogError("XRenderD3D12: %s failed (0x%08X)", szWhat, (unsigned)hr);
  return true;
}

}

CD3D12Device::~CD3D12Device()
{
  Shutdown();
}

bool CD3D12Device::Init(HWND hWnd, int nWidth, int nHeight, int nDebug, int nDred)
{
  // DRED is the runtime's (no debug layer needed); set before the device is made.
  m_nDred = 0;
  if (nDred)
  {
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> pDred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&pDred))))
    {
      pDred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      pDred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      pDred->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      // Level 1: only the markers are breadcrumbs, not every command (cheaper).
      ComPtr<ID3D12DeviceRemovedExtendedDataSettings2> pDred2;
      const bool bMarkers = nDred == 1 && SUCCEEDED(pDred.As(&pDred2));
      if (bMarkers)
        pDred2->UseMarkersOnlyAutoBreadcrumbs(TRUE);
      m_nDred = bMarkers ? 1 : 2;
      iLog->Log("XRenderD3D12: DRED on (page faults, breadcrumbs of %s)", bMarkers ? "the markers" : "every command");
    }
    else
      iLog->LogWarning("XRenderD3D12: no DRED settings (ID3D12DeviceRemovedExtendedDataSettings1)");
  }

  const bool bDebug = nDebug != 0;
  UINT nFactoryFlags = 0;
  if (bDebug)
  {
    ComPtr<ID3D12Debug> pDebug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&pDebug))))
    {
      pDebug->EnableDebugLayer();
      // GPU based validation turns the frames of the water's rays (d3d12_RTReflections) black,
      // without a message: the debug layer alone checks them.
      ComPtr<ID3D12Debug1> pDebug1;
      const bool bGPU = nDebug != 2 && SUCCEEDED(pDebug.As(&pDebug1));
      if (bGPU)
        pDebug1->SetEnableGPUBasedValidation(TRUE);
      nFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
      iLog->Log(bGPU ? "XRenderD3D12: debug layer and GPU based validation on" : "XRenderD3D12: debug layer on");
    }
    else
      iLog->LogWarning("XRenderD3D12: the debug layer is not installed (Graphics Tools)");
  }

  if (Failed(CreateDXGIFactory2(nFactoryFlags, IID_PPV_ARGS(&m_pFactory)), "CreateDXGIFactory2"))
    return false;
  m_nFactoryFlags = nFactoryFlags;
  m_hWnd = hWnd;

  // The first hardware adapter that makes a feature level 11_0 device, high performance first.
  ComPtr<IDXGIFactory6> pFactory6;
  m_pFactory.As(&pFactory6);
  for (UINT i = 0; !m_pDevice; i++)
  {
    ComPtr<IDXGIAdapter1> pAdapter;
    HRESULT hr = pFactory6 ? pFactory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&pAdapter))
                           : m_pFactory->EnumAdapters1(i, &pAdapter);
    if (FAILED(hr))
      break;
    DXGI_ADAPTER_DESC1 Desc;
    pAdapter->GetDesc1(&Desc);
    if (Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
      continue;
    if (SUCCEEDED(D3D12CreateDevice(pAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_pDevice))))
    {
      m_pAdapter = pAdapter;
      WideCharToMultiByte(CP_UTF8, 0, Desc.Description, -1, m_szAdapter, sizeof(m_szAdapter), nullptr, nullptr);
      iLog->Log("XRenderD3D12: adapter '%s', %u MB video memory", m_szAdapter, (unsigned)(Desc.DedicatedVideoMemory >> 20));
    }
  }
  if (!m_pDevice)
  {
    iLog->LogError("XRenderD3D12: no Direct3D 12 adapter (feature level 11_0)");
    return false;
  }
  if (Failed(CreateD3D12Allocator(m_pDevice.Get(), m_pAdapter.Get(), m_pAllocator), "D3D12MA::CreateAllocator"))
    return false;

  // The messages are kept for LogDebugMessages; nothing breaks into a debugger. Not kept: the
  // hint that a clear of an off screen target is not to its optimised clear colour (the
  // reflection's is the scene's clear colour, which changes), and the one that a pixel shader
  // writes a colour no target takes (the shadow maps' pipelines: depth only, with the general
  // program's pixel shader for its alpha test).
  if (bDebug && SUCCEEDED(m_pDevice.As(&m_pInfoQueue)))
  {
    m_pInfoQueue->SetMessageCountLimit(4096);
    D3D12_MESSAGE_ID DenyIDs[] = { D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
                                   D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_RENDERTARGETVIEW_NOT_SET };
    D3D12_INFO_QUEUE_FILTER Filter = {};
    Filter.DenyList.NumIDs = (UINT)std::size(DenyIDs);
    Filter.DenyList.pIDList = DenyIDs;
    m_pInfoQueue->AddStorageFilterEntries(&Filter);
    m_pDebugLog.reset(fopen("XRenderD3D12_debug.txt", "w"));
    if (m_pDebugLog)
    {
      fprintf(m_pDebugLog.get(), "# the Direct3D 12 debug layer's errors and warnings\n");
      fflush(m_pDebugLog.get());
    }
  }

  D3D12_COMMAND_QUEUE_DESC QueueDesc = {};
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (Failed(m_pDevice->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&m_pQueue)), "CreateCommandQueue"))
    return false;
  m_pQueue->SetName(L"XRenderD3D12 frame");

  ComPtr<IDXGIFactory5> pFactory5;
  if (SUCCEEDED(m_pFactory.As(&pFactory5)))
  {
    BOOL bTearing = FALSE;
    if (SUCCEEDED(pFactory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &bTearing, sizeof(bTearing))))
      m_bTearing = bTearing != FALSE;
  }

  m_nWidth = std::max(nWidth, 1);
  m_nHeight = std::max(nHeight, 1);
  DXGI_SWAP_CHAIN_DESC1 SwapDesc = {};
  SwapDesc.Width = m_nWidth;
  SwapDesc.Height = m_nHeight;
  SwapDesc.Format = D3D12_BACKBUFFER_FORMAT;
  SwapDesc.SampleDesc.Count = 1;
  SwapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  SwapDesc.BufferCount = D3D12_BACKBUFFERS;
  SwapDesc.Scaling = DXGI_SCALING_STRETCH;
  SwapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  SwapDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  SwapDesc.Flags = SwapChainFlags();
  ComPtr<IDXGISwapChain1> pSwapChain1;
  if (Failed(m_pFactory->CreateSwapChainForHwnd(m_pQueue.Get(), hWnd, &SwapDesc, nullptr, nullptr, &pSwapChain1), "CreateSwapChainForHwnd")
    || Failed(pSwapChain1.As(&m_pSwapChain), "IDXGISwapChain3"))
    return false;
  m_pSwapChain->SetMaximumFrameLatency(D3D12_FRAMES);
  m_hFrameLatency = m_pSwapChain->GetFrameLatencyWaitableObject();
  m_nPresentsOpen = 0;
  // The window is the engine's: no DXGI full screen switch on Alt+Enter.
  m_pFactory->MakeWindowAssociation(hWnd, DXGI_MWA_NO_ALT_ENTER);

  D3D12_DESCRIPTOR_HEAP_DESC HeapDesc = {};
  // The back buffers' views, then the scene targets' (colour, motion vectors, the upscaler's
  // depth; the depth buffer's after the back buffers' in the DSV heap), the HDR target's, the
  // frame target's, the highlight layer's, two null ones, MSAA's colour and ambient light and two null
  // multisampled ones (SceneRTV). The DSV heap: the depth buffer's, the scene's, then the same read only
  // (ReadOnlyDSV), then MSAA's and the same read only (MsaaDSV).
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  HeapDesc.NumDescriptors = D3D12_BACKBUFFERS + 12;
  if (Failed(m_pDevice->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&m_pRTVHeap)), "CreateDescriptorHeap (RTV)"))
    return false;
  m_nRTVSize = m_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  // The null targets in the places of the motion vectors and the upscaler's depth before the
  // ambient light without an upscaler (BindAmbient).
  D3D12_RENDER_TARGET_VIEW_DESC NullView = {};
  NullView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  NullView.Format = D3D12_VELOCITY_FORMAT;
  m_pDevice->CreateRenderTargetView(nullptr, &NullView, SceneRTV(6));
  NullView.Format = D3D12_UPSCALE_DEPTH_FORMAT;
  m_pDevice->CreateRenderTargetView(nullptr, &NullView, SceneRTV(7));
  NullView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
  NullView.Format = D3D12_VELOCITY_FORMAT;
  m_pDevice->CreateRenderTargetView(nullptr, &NullView, SceneRTV(10));
  NullView.Format = D3D12_UPSCALE_DEPTH_FORMAT;
  m_pDevice->CreateRenderTargetView(nullptr, &NullView, SceneRTV(11));
  HeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  HeapDesc.NumDescriptors = 6;
  if (Failed(m_pDevice->CreateDescriptorHeap(&HeapDesc, IID_PPV_ARGS(&m_pDSVHeap)), "CreateDescriptorHeap (DSV)"))
    return false;

  for (auto &pAllocator : m_pAllocators)
  {
    if (Failed(m_pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&pAllocator)), "CreateCommandAllocator"))
      return false;
  }
  if (Failed(m_pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_pAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_pCmdList)), "CreateCommandList"))
    return false;
  m_pCmdList->SetName(L"XRenderD3D12 frame");
  m_pCmdList->Close();
  if (Failed(m_pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_pFence)), "CreateFence") ||
      Failed(m_pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_pFlushFence)), "CreateFence (flush)"))
    return false;
  m_hFenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  // The compute queue for work beside the frame's (without it, that work is in the frame's list).
  QueueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  bool bCompute = SUCCEEDED(m_pDevice->CreateCommandQueue(&QueueDesc, IID_PPV_ARGS(&m_pComputeQueue)));
  for (auto &pAllocator : m_pComputeAllocators)
    bCompute = bCompute && SUCCEEDED(m_pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&pAllocator)));
  bCompute = bCompute &&
    SUCCEEDED(m_pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, m_pComputeAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_pComputeList))) &&
    SUCCEEDED(m_pComputeList->Close()) && SUCCEEDED(m_pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_pUploadFence))) &&
    SUCCEEDED(m_pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_pComputeFence)));
  if (bCompute)
  {
    m_pComputeQueue->SetName(L"XRenderD3D12 compute");
    m_pComputeList->SetName(L"XRenderD3D12 compute");
    uint64 nComputeFrequency = 0;
    D3D12_QUERY_HEAP_DESC QueryDesc = {};
    QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    QueryDesc.Count = D3D12_FRAMES * COMPUTE_LISTS * 2;
    const D3D12_RESOURCE_DESC Desc = D3D12BufferDesc(sizeof(uint64) * QueryDesc.Count);
    if (FAILED(m_pComputeQueue->GetTimestampFrequency(&nComputeFrequency)) || !nComputeFrequency ||
        FAILED(m_pDevice->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&m_pComputeTimestamps))) ||
        FAILED(CreateResource(D3D12_HEAP_TYPE_READBACK, Desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, ED3D12Memory::Committed,
                              L"XRenderD3D12 compute timestamps", m_pComputeTimestampReadback)))
      m_pComputeTimestamps.Reset();
    else
      m_fComputeTimestampMs = 1000.0 / (double)nComputeFrequency;
  }
  else
  {
    iLog->Log("XRenderD3D12: no compute queue; the work beside the frame's goes in the frame's command list");
    m_pComputeQueue.Reset();
    m_pComputeList.Reset();
    for (auto &p : m_pComputeAllocators)
      p.Reset();
  }

  // GPU timing: a timestamp query heap and its readback buffer (none: no timing).
  uint64 nFrequency = 0;
  D3D12_QUERY_HEAP_DESC QueryDesc = {};
  QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  QueryDesc.Count = D3D12_FRAMES * GPU_MARKS;
  if (SUCCEEDED(m_pQueue->GetTimestampFrequency(&nFrequency)) && nFrequency &&
      SUCCEEDED(m_pDevice->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&m_pTimestamps))))
  {
    const D3D12_RESOURCE_DESC Desc = D3D12BufferDesc(sizeof(uint64) * D3D12_FRAMES * GPU_MARKS);
    if (FAILED(CreateResource(D3D12_HEAP_TYPE_READBACK, Desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, ED3D12Memory::Committed,
                              L"XRenderD3D12 timestamps", m_pTimestampReadback)))
      m_pTimestamps.Reset();
    m_fTimestampMs = 1000.0 / (double)nFrequency;
  }

  // Occlusion queries and their readback buffer (none: no queries).
  QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
  QueryDesc.Count = D3D12_FRAMES * OCCLUSION_QUERIES;
  if (SUCCEEDED(m_pDevice->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&m_pOcclusion))))
  {
    const D3D12_RESOURCE_DESC Desc = D3D12BufferDesc(sizeof(uint64) * D3D12_FRAMES * OCCLUSION_QUERIES);
    if (FAILED(CreateResource(D3D12_HEAP_TYPE_READBACK, Desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, ED3D12Memory::Committed,
                              L"XRenderD3D12 occlusion counts", m_pOcclusionReadback)))
      m_pOcclusion.Reset();
  }
  return CreateSwapChainBuffers();
}

bool CD3D12Device::CreateSwapChainBuffers()
{
  D3D12_CPU_DESCRIPTOR_HANDLE hRTV = m_pRTVHeap->GetCPUDescriptorHandleForHeapStart();
  for (int i = 0; i < D3D12_BACKBUFFERS; i++)
  {
    if (Failed(m_pSwapChain->GetBuffer(i, IID_PPV_ARGS(&m_pBackBuffers[i])), "IDXGISwapChain::GetBuffer"))
      return false;
    // The swap chain's buffers, the depth buffer, the frame target and the highlight layer: their states kept (TrackState).
    TrackState(m_pBackBuffers[i].Get(), D3D12_RESOURCE_STATE_PRESENT);
    m_pDevice->CreateRenderTargetView(m_pBackBuffers[i].Get(), nullptr, hRTV);
    hRTV.ptr += m_nRTVSize;
  }

  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = m_nWidth;
  Desc.Height = m_nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  // Typeless, so that it can also be read (ambient occlusion); drawn into as D3D12_DEPTH_FORMAT.
  Desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_DEPTH_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 depth", m_pDepth), "CreateResource (depth)"))
    return false;
  TrackState(m_pDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
  View.Format = D3D12_DEPTH_FORMAT;
  View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  m_pDevice->CreateDepthStencilView(m_pDepth.Get(), &View, m_pDSVHeap->GetCPUDescriptorHandleForHeapStart());
  View.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
  m_pDevice->CreateDepthStencilView(m_pDepth.Get(), &View, ReadOnlyDSV(false));
  m_nBackBuffer = m_pSwapChain->GetCurrentBackBufferIndex();
  return !m_bLayer || CreateLayer();
}

void CD3D12Device::ReleaseSwapChainBuffers()
{
  // Released once the GPU is done (the caller waited): forgotten by the tracker, their addresses may come again.
  const auto Release = [this](auto &p)
  {
    ForgetState(p.Get());
    p.Reset();
  };
  for (auto &p : m_pBackBuffers)
    Release(p);
  Release(m_pDepth);
  Release(m_pFrame);
  Release(m_pHighlight);
  Release(m_pSdrFrame);
  m_bSdrFrame = false;
  m_bHighlightBound = false;
}

void CD3D12Device::Shutdown()
{
  if (m_pQueue && m_pFence)
    WaitForGPU();
  ReleaseSceneTargets();
  SetHdrTarget(false);
  SetMsaaTargets(0, DXGI_FORMAT_UNKNOWN);
  m_Deferred.clear();
  ReleaseSwapChainBuffers();
  m_pCmdList.Reset();
  for (auto &p : m_pAllocators)
    p.Reset();
  m_pComputeList.Reset();
  for (auto &p : m_pComputeAllocators)
    p.Reset();
  m_pComputeQueue.Reset();
  m_pUploadFence.Reset();
  m_pComputeFence.Reset();
  m_pComputeTimestamps.Reset();
  m_pComputeTimestampReadback.Reset();
  m_pTimestamps.Reset();
  m_pTimestampReadback.Reset();
  m_pOcclusion.Reset();
  m_pOcclusionReadback.Reset();
  m_OcclusionResults.clear();
  for (int &n : m_nOcclusions)
    n = 0;
  m_pFence.Reset();
  m_pFlushFence.Reset();
  if (m_hFenceEvent)
  {
    CloseHandle(m_hFenceEvent);
    m_hFenceEvent = nullptr;
  }
  m_pRTVHeap.Reset();
  m_pDSVHeap.Reset();
  if (m_hFrameLatency)
  {
    CloseHandle(m_hFrameLatency);
    m_hFrameLatency = nullptr;
  }
  m_pSwapChain.Reset();
  m_pQueue.Reset();
  LogDebugMessages();
  m_pInfoQueue.Reset();
  // Every part of the renderer let its memory go before this: what is held now leaks or outlives the device.
  LogMemory("at the device's shutdown", true);
  m_pAllocator.Reset();
  m_pDevice.Reset();
  m_pAdapter.Reset();
  m_pFactory.Reset();
  m_bInFrame = false;
}

bool CD3D12Device::Resize(int nWidth, int nHeight)
{
  if (!m_pSwapChain)
    return false;
  if (nWidth <= 0 || nHeight <= 0 || (nWidth == m_nWidth && nHeight == m_nHeight && m_pBackBuffers[0]))
    return true;
  const bool bInFrame = m_bInFrame;
  if (bInFrame)
    EndFrame(false, false);
  WaitForGPU();
  ReleaseSceneTargets();
  SetHdrTarget(false);
  ReleaseSwapChainBuffers();
  const UINT nFlags = SwapChainFlags();
  bool bOk = !Failed(m_pSwapChain->ResizeBuffers(D3D12_BACKBUFFERS, nWidth, nHeight, m_SwapChainFormat, nFlags), "IDXGISwapChain::ResizeBuffers");
  if (bOk)
  {
    m_nWidth = nWidth;
    m_nHeight = nHeight;
  }
  else  // the size before again
    m_pSwapChain->ResizeBuffers(D3D12_BACKBUFFERS, m_nWidth, m_nHeight, m_SwapChainFormat, nFlags);
  bOk = CreateSwapChainBuffers() && bOk;
  if (bInFrame)
    BeginFrame();
  return bOk;
}

void CD3D12Device::Execute(ID3D12CommandQueue *pQueue, ID3D12CommandList *pList)
{
  if (!m_bRemovedReported && SUCCEEDED(m_pDevice->GetDeviceRemovedReason()))
    pQueue->ExecuteCommandLists(1, &pList);
}

uint64 CD3D12Device::Signal()
{
  const uint64 nValue = m_nNextFence++;
  m_pQueue->Signal(m_pFence.Get(), nValue);
  return nValue;
}

uint64 CD3D12Device::GetCompletedFence() const
{
  return m_pFence ? m_pFence->GetCompletedValue() : 0;
}

void CD3D12Device::WaitForFence(uint64 nValue)
{
  WaitForValue(m_pFence.Get(), nValue);
}

void CD3D12Device::WaitForValue(ID3D12Fence *pFence, uint64 nValue)
{
  if (pFence->GetCompletedValue() >= nValue)
    return;
  pFence->SetEventOnCompletion(nValue, m_hFenceEvent);
  // The event may be an earlier wait's: the fence's value decides. A slow GPU (a debugger's capture, no TDR) is waited
  // for: the memory it still reads is written next.
  while (pFence->GetCompletedValue() < nValue)
  {
    if (WaitForSingleObject(m_hFenceEvent, 10000) != WAIT_TIMEOUT)
      continue;
    const HRESULT hrReason = m_pDevice->GetDeviceRemovedReason();
    iLog->LogError("XRenderD3D12: the GPU did not finish within 10 s (device removed reason 0x%08X)", (unsigned)hrReason);
    if (FAILED(hrReason))
    {
      ReportDeviceRemoved(S_OK, "a wait for the GPU");
      return;
    }
  }
}

void CD3D12Device::WaitForGPU()
{
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->Flush();
  if (!m_bInFrame)
  {
    WaitForFence(Signal());
    return;
  }
  // The frame's list is recorded but not submitted, and what it uses may have been released with
  // the frame's fence (GetFrameFence: DeferredRelease, the ray scene's pools, the descriptors). That
  // value signalled now would free them before the list runs; EndFrame signals it after the list.
  // The frames before have their values done by the time this one is. The compute list of the frame
  // too, and the frame's list after it from here on.
  QueueWaitAsyncCompute();
  m_pQueue->Signal(m_pFlushFence.Get(), ++m_nFlushFence);
  WaitForValue(m_pFlushFence.Get(), m_nFlushFence);
}

void CD3D12Device::DeferredRelease(IUnknown *p)
{
  if (!p)
    return;
  // A resource's address may come again (the barriers' tracker and check forget it; a key alone, never called).
  ForgetState(reinterpret_cast<ID3D12Resource *>(p));
  SDeferred d;
  d.pObject.Attach(p);
  d.nFence = m_nNextFence;
  m_Deferred.push_back(std::move(d));
}

void CD3D12Device::DeferredRelease(CD3D12Resource &r)
{
  if (!r)
    return;
  ForgetState(r.Get());
  SDeferred d;
  d.Memory = std::move(r);
  d.nFence = m_nNextFence;
  m_Deferred.push_back(std::move(d));
}

HRESULT CD3D12Device::CreateResource(D3D12_HEAP_TYPE eHeap, const D3D12_RESOURCE_DESC &Desc, D3D12_RESOURCE_STATES eState,
                                     const D3D12_CLEAR_VALUE *pClear, ED3D12Memory eMemory, const wchar_t *szName, CD3D12Resource &Out)
{
  const HRESULT hr = CD3D12Resource::Create(m_pAllocator.Get(), eHeap, Desc, eState, pClear, eMemory, szName, Out);
  if (FAILED(hr))
    return hr;
  Out.CountIn(m_pChurn);
  if (szName && NamesObjects())
    Out->SetName(szName);
  return hr;
}

HRESULT CD3D12Device::CreateAlias(const CD3D12Resource &Base, const D3D12_RESOURCE_DESC &Desc, D3D12_RESOURCE_STATES eState, const wchar_t *szName,
                                  CD3D12Resource &Out)
{
  const HRESULT hr = CD3D12Resource::CreateAlias(Base, Desc, eState, Out);
  if (SUCCEEDED(hr) && szName && NamesObjects())
    Out->SetName(szName);
  return hr;
}

void CD3D12Device::ActivateAlias(ID3D12Resource *pBefore, ID3D12Resource *pAfter, D3D12_RESOURCE_STATES eWrite)
{
  if (!m_bInFrame || !pAfter)
    return;
  D3D12_RESOURCE_BARRIER Barrier = {};
  Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  Barrier.Aliasing.pResourceBefore = pBefore;
  Barrier.Aliasing.pResourceAfter = pAfter;
  ResourceBarriers(1, &Barrier);
  Require(pAfter, eWrite);
  // Its memory as the other left it: discarded, so that the GPU keeps nothing of its compression state.
  FlushBarriers();
  m_pCmdList->DiscardResource(pAfter, nullptr);  // barriers flushed
}

void CD3D12Device::CollectGarbage()
{
  const uint64 nDone = GetCompletedFence();
  std::erase_if(m_Deferred, [nDone](const SDeferred &d) { return d.nFence <= nDone; });
  if (g_pRenderer->m_pDescriptors)
    g_pRenderer->m_pDescriptors->CollectGarbage(nDone);
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::GetBackBufferRTV() const
{
  return m_pFrame ? SceneRTV(4) : SwapChainRTV();
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::SwapChainRTV() const
{
  D3D12_CPU_DESCRIPTOR_HANDLE h = m_pRTVHeap->GetCPUDescriptorHandleForHeapStart();
  h.ptr += m_nBackBuffer * m_nRTVSize;
  return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::GetDSV() const
{
  return m_pDSVHeap->GetCPUDescriptorHandleForHeapStart();
}

bool CD3D12Device::CreateOffscreenTargets(int nWidth, int nHeight, CD3D12Resource &pColor, CD3D12Resource &pDepth,
                                          D3D12_CPU_DESCRIPTOR_HANDLE hRTV, D3D12_CPU_DESCRIPTOR_HANDLE hDSV, DXGI_FORMAT Format, int nMips,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE *phMipRTV)
{
  if (!m_pDevice || nWidth <= 0 || nHeight <= 0 || !hRTV.ptr || !hDSV.ptr || nMips < 1 || (nMips > 1 && !phMipRTV))
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = nWidth;
  Desc.Height = nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = (UINT16)nMips;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  // Optimised for a clear to 0 (the sprites'; the reflection is cleared to the scene's clear
  // colour).
  D3D12_CLEAR_VALUE ColorClear = {};
  ColorClear.Format = Format;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &ColorClear, ED3D12Memory::Committed,
                            L"XRenderD3D12 off screen colour", pColor), "CreateResource (off screen colour)"))
    return false;
  Desc.MipLevels = 1;
  Desc.Format = D3D12_DEPTH_FORMAT;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_DEPTH_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 off screen depth", pDepth), "CreateResource (off screen depth)"))
  {
    pColor.Reset();
    return false;
  }
  m_pDevice->CreateRenderTargetView(pColor.Get(), nullptr, hRTV);
  for (int i = 1; i < nMips; i++)
  {
    D3D12_RENDER_TARGET_VIEW_DESC View = {};
    View.Format = Format;
    View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    View.Texture2D.MipSlice = (UINT)i;
    m_pDevice->CreateRenderTargetView(pColor.Get(), &View, phMipRTV[i - 1]);
  }
  m_pDevice->CreateDepthStencilView(pDepth.Get(), nullptr, hDSV);
  // Their states kept, each level's (SetOffscreenTargets makes one a target while the one above is read).
  TrackState(pColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, (UINT)nMips);
  TrackState(pDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  return true;
}

bool CD3D12Device::CreateCubeTargets(int nSize, CD3D12Resource &pColor, CD3D12Resource &pDepth, const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[6],
                                     D3D12_CPU_DESCRIPTOR_HANDLE hDSV, DXGI_FORMAT Format)
{
  if (!m_pDevice || nSize <= 0 || !hDSV.ptr || std::any_of(hRTV, hRTV + 6, [](const D3D12_CPU_DESCRIPTOR_HANDLE &h) { return !h.ptr; }))
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = nSize;
  Desc.Height = nSize;
  Desc.DepthOrArraySize = 6;
  Desc.MipLevels = 1;
  Desc.Format = Format;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_CLEAR_VALUE ColorClear = {};
  ColorClear.Format = Format;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &ColorClear, ED3D12Memory::Committed,
                            L"XRenderD3D12 cube colour", pColor), "CreateResource (cube colour)"))
    return false;
  Desc.DepthOrArraySize = 1;
  Desc.Format = D3D12_DEPTH_FORMAT;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_DEPTH_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 cube depth", pDepth), "CreateResource (cube depth)"))
  {
    pColor.Reset();
    return false;
  }
  for (UINT i = 0; i < 6; i++)
  {
    D3D12_RENDER_TARGET_VIEW_DESC View = {};
    View.Format = Format;
    View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    View.Texture2DArray.FirstArraySlice = i;
    View.Texture2DArray.ArraySize = 1;
    m_pDevice->CreateRenderTargetView(pColor.Get(), &View, hRTV[i]);
  }
  m_pDevice->CreateDepthStencilView(pDepth.Get(), nullptr, hDSV);
  // Their states kept, each face's.
  TrackState(pColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 6);
  TrackState(pDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  return true;
}

void CD3D12Device::SetOffscreenTargets(ID3D12Resource *pColor, D3D12_CPU_DESCRIPTOR_HANDLE hRTV, D3D12_CPU_DESCRIPTOR_HANDLE hDSV, int nWidth, int nHeight,
                                       UINT nSubresource)
{
  if (!m_bInFrame || !pColor)
    return;
  m_nStateEpoch++;
  EndOffscreen();
  // From the state the device keeps (the device's and the upload's targets: TrackState; one level of the water's
  // reflection while the one above is read), another from PIXEL_SHADER_RESOURCE, where every offscreen target rests.
  RequireOr(pColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET, nSubresource);
  m_Bound.Clear();
  m_Bound.Add(pColor, D3D12_RESOURCE_STATE_RENDER_TARGET, nSubresource);
  m_pOffscreen = pColor;
  m_nOffscreenSubresource = nSubresource;
  m_hOffscreenRTV = hRTV;
  m_hOffscreenDSV = hDSV;
  m_nOffscreenWidth = nWidth;
  m_nOffscreenHeight = nHeight;
  m_OffscreenFormat = pColor->GetDesc().Format;
  m_pCmdList->OMSetRenderTargets(1, &hRTV, FALSE, hDSV.ptr ? &hDSV : nullptr);
  const D3D12_VIEWPORT vp = { 0, 0, (float)nWidth, (float)nHeight, 0, 1 };
  const D3D12_RECT rc = { 0, 0, nWidth, nHeight };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

bool CD3D12Device::CreateShadowMap(int nSize, CD3D12Resource &pDepth, D3D12_CPU_DESCRIPTOR_HANDLE hDSV)
{
  if (!m_pDevice || nSize <= 0 || !hDSV.ptr)
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = nSize;
  Desc.Height = nSize;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R32_TYPELESS;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_SHADOW_MAP_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  // Placed: the characters' shadow maps come a dozen at once when a turn brings them into view.
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &Clear, ED3D12Memory::Placed,
                            L"XRenderD3D12 shadow map", pDepth), "CreateResource (shadow map)"))
    return false;
  D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
  View.Format = D3D12_SHADOW_MAP_FORMAT;
  View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  m_pDevice->CreateDepthStencilView(pDepth.Get(), &View, hDSV);
  TrackState(pDepth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  return true;
}

bool CD3D12Device::CreateShadowMapArray(int nSize, int nSlices, CD3D12Resource &pDepth, const D3D12_CPU_DESCRIPTOR_HANDLE *phDSV)
{
  if (!m_pDevice || nSize <= 0 || nSlices <= 0 || !phDSV)
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = nSize;
  Desc.Height = nSize;
  Desc.DepthOrArraySize = (UINT16)nSlices;
  Desc.MipLevels = 1;
  Desc.Format = DXGI_FORMAT_R32_TYPELESS;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_SHADOW_MAP_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 shadow map array", pDepth), "CreateResource (shadow map array)"))
    return false;
  for (int i = 0; i < nSlices; i++)
  {
    if (!phDSV[i].ptr)
      return false;
    D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
    View.Format = D3D12_SHADOW_MAP_FORMAT;
    View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    View.Texture2DArray.FirstArraySlice = i;
    View.Texture2DArray.ArraySize = 1;
    m_pDevice->CreateDepthStencilView(pDepth.Get(), &View, phDSV[i]);
  }
  if (!phDSV[nSlices].ptr)
    return false;
  D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
  View.Format = D3D12_SHADOW_MAP_FORMAT;
  View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
  View.Texture2DArray.ArraySize = nSlices;
  m_pDevice->CreateDepthStencilView(pDepth.Get(), &View, phDSV[nSlices]);
  TrackState(pDepth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nSlices);
  return true;
}

void CD3D12Device::SetShadowMapTarget(ID3D12Resource *pDepth, D3D12_CPU_DESCRIPTOR_HANDLE hDSV, int nSize)
{
  if (!m_bInFrame || !pDepth)
    return;
  m_nStateEpoch++;
  if (m_pOffscreen != pDepth || !m_bOffscreenShadowMap)
  {
    EndOffscreen();
    RequireOr(pDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  }
  m_Bound.Clear();
  m_Bound.Add(pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  m_pOffscreen = pDepth;
  m_nOffscreenSubresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  m_bOffscreenShadowMap = true;
  m_OffscreenFormat = DXGI_FORMAT_UNKNOWN;
  m_hOffscreenRTV = {};
  m_hOffscreenDSV = hDSV;
  m_nOffscreenWidth = nSize;
  m_nOffscreenHeight = nSize;
  m_pCmdList->OMSetRenderTargets(0, nullptr, FALSE, &hDSV);
  const D3D12_VIEWPORT vp = { 0, 0, (float)nSize, (float)nSize, 0, 1 };
  const D3D12_RECT rc = { 0, 0, nSize, nSize };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

void CD3D12Device::BindSecondTarget(ID3D12Resource *pSecond, D3D12_CPU_DESCRIPTOR_HANDLE hRTV)
{
  if (!m_bInFrame || !pSecond || !hRTV.ptr || !m_pOffscreen || m_bOffscreenShadowMap || m_hOffscreenDSV.ptr || m_pOffscreenSecond)
    return;
  m_nStateEpoch++;
  RequireOr(pSecond, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  m_Bound.Add(pSecond, D3D12_RESOURCE_STATE_RENDER_TARGET);
  m_pOffscreenSecond = pSecond;
  m_hOffscreenSecondRTV = hRTV;
  const D3D12_CPU_DESCRIPTOR_HANDLE hRTVs[2] = { m_hOffscreenRTV, hRTV };
  m_pCmdList->OMSetRenderTargets(2, hRTVs, FALSE, nullptr);
}

void CD3D12Device::EndOffscreen()
{
  if (!m_pOffscreen)
    return;
  RequireOr(m_pOffscreen, m_bOffscreenShadowMap ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, m_nOffscreenSubresource);
  if (m_pOffscreenSecond)
    RequireOr(m_pOffscreenSecond, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  // Nothing is drawn until targets are bound again (no target kept as one for draws that should not come).
  m_Bound.Clear();
  m_pOffscreen = m_pOffscreenSecond = nullptr;
  m_hOffscreenSecondRTV = {};
  m_bOffscreenShadowMap = false;
}

void CD3D12Device::RequireOr(ID3D12Resource *pRes, D3D12_RESOURCE_STATES Untracked, D3D12_RESOURCE_STATES After, UINT nSubresource)
{
  if (m_Barriers.IsRegistered(pRes))
    Require(pRes, After, nSubresource);
  else if (Untracked != After)
    RawBarrier(pRes, Untracked, After, nSubresource);
}

D3D12_RESOURCE_STATES CD3D12Device::StateOr(ID3D12Resource *pRes, D3D12_RESOURCE_STATES Untracked) const
{
  return m_Barriers.IsRegistered(pRes) ? m_Barriers.GetState(pRes) : Untracked;
}

void CD3D12Device::SetBackBufferTargets()
{
  m_nStateEpoch++;
  EndOffscreen();
  // The targets bound, in the states they are drawn in (FlushBarriersForDraw; the null views have no resource).
  constexpr D3D12_RESOURCE_STATES RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
  const D3D12_RESOURCE_STATES DepthState = m_bDepthReadOnly ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE;
  m_Bound.Clear();
  if (m_bInScene)
  {
    for (ID3D12Resource *p : { m_pSceneColor.Get(), m_pSceneVelocity.Get(), m_pUpscaleDepth.Get() })
      m_Bound.Add(p, RT);
    m_Bound.Add(m_pSceneDepth.Get(), DepthState);
  }
  if (m_bInScene && m_hPathRTV[0].ptr)
  {
    // The path tracer's G-buffer in the places of the ambient light and after it.
    const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[8] = { SceneRTV(0),   SceneRTV(1),   SceneRTV(2),   m_hPathRTV[0],
                                                  m_hPathRTV[1], m_hPathRTV[2], m_hPathRTV[3], m_hPathRTV[4] };
    const D3D12_CPU_DESCRIPTOR_HANDLE hDSV = m_bDepthReadOnly ? ReadOnlyDSV(true) : SceneDSV();
    m_pCmdList->OMSetRenderTargets(8, hRTV, FALSE, &hDSV);
    for (ID3D12Resource *p : m_pPathResources)
      m_Bound.Add(p, RT);
  }
  else if (m_bInScene)
  {
    const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[4] = { SceneRTV(0), SceneRTV(1), SceneRTV(2), m_hAmbientRTV };
    const D3D12_CPU_DESCRIPTOR_HANDLE hDSV = m_bDepthReadOnly ? ReadOnlyDSV(true) : SceneDSV();
    m_pCmdList->OMSetRenderTargets(m_hAmbientRTV.ptr ? 4 : 3, hRTV, FALSE, &hDSV);
    if (m_hAmbientRTV.ptr)
      m_Bound.Add(m_pAmbientResource, RT);
  }
  else if (m_bInMsaa)
  {
    // MSAA's targets in the places of the main view's (BeginMsaa).
    const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[4] = { SceneRTV(8), SceneRTV(10), SceneRTV(11), SceneRTV(9) };
    const D3D12_CPU_DESCRIPTOR_HANDLE hDSV = MsaaDSV(m_bDepthReadOnly);
    m_pCmdList->OMSetRenderTargets(m_hAmbientRTV.ptr ? 4 : 1, hRTV, FALSE, &hDSV);
    m_Bound.Add(m_pMsaaColor.Get(), RT);
    if (m_hAmbientRTV.ptr)
      m_Bound.Add(m_pMsaaAmbient.Get(), RT);
    m_Bound.Add(m_pMsaaDepth.Get(), DepthState);
  }
  else
  {
    const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[4] = { m_bInHdr ? SceneRTV(3) : GetBackBufferRTV(), SceneRTV(6), SceneRTV(7), m_hAmbientRTV };
    const D3D12_CPU_DESCRIPTOR_HANDLE hDSV = m_bDepthReadOnly ? ReadOnlyDSV(false) : GetDSV();
    m_pCmdList->OMSetRenderTargets(m_hAmbientRTV.ptr ? 4 : 1, hRTV, FALSE, &hDSV);
    m_Bound.Add(m_bInHdr ? m_pHdrColor.Get() : GetBackBuffer(), RT);
    if (m_hAmbientRTV.ptr)
      m_Bound.Add(m_pAmbientResource, RT);
    m_Bound.Add(m_pDepth.Get(), DepthState);
  }
  const int w = GetMainWidth(), h = GetMainHeight();
  const D3D12_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
  const D3D12_RECT rc = { 0, 0, w, h };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

void CD3D12Device::BindAmbient(D3D12_CPU_DESCRIPTOR_HANDLE hRTV, ID3D12Resource *pResource)
{
  // With MSAA the multisampled ambient light: cleared as the caller cleared its own (to 0), resolved into it
  // when unbound.
  if (m_bInFrame && m_bInMsaa)
  {
    static const float Zero[4] = {};
    if (hRTV.ptr && !m_hAmbientRTV.ptr)
    {
      Require(m_pMsaaAmbient.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
      ClearRenderTargetView(SceneRTV(9), Zero);
    }
    else if (!hRTV.ptr && m_hAmbientRTV.ptr && m_pAmbientResource)
      ResolveInto(m_pAmbientResource, D3D12_RESOURCE_STATE_RENDER_TARGET, m_pMsaaAmbient.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                  D3D12_AMBIENT_FORMAT);
  }
  m_hAmbientRTV = hRTV;
  m_pAmbientResource = hRTV.ptr ? pResource : nullptr;
  if (m_bInFrame && !m_pOffscreen)
    SetBackBufferTargets();
}

void CD3D12Device::BindPathTargets(D3D12_CPU_DESCRIPTOR_HANDLE hAlbedo, D3D12_CPU_DESCRIPTOR_HANDLE hNormal, D3D12_CPU_DESCRIPTOR_HANDLE hSun,
                                   D3D12_CPU_DESCRIPTOR_HANDLE hSpecular, D3D12_CPU_DESCRIPTOR_HANDLE hLightmap, ID3D12Resource *const *ppResources)
{
  m_hPathRTV[0] = hAlbedo;
  m_hPathRTV[1] = hNormal;
  m_hPathRTV[2] = hSun;
  m_hPathRTV[3] = hSpecular;
  m_hPathRTV[4] = hLightmap;
  for (int i = 0; i < 5; i++)
    m_pPathResources[i] = ppResources && m_hPathRTV[i].ptr ? ppResources[i] : nullptr;
  if (m_bInFrame && !m_pOffscreen)
    SetBackBufferTargets();
}

void CD3D12Device::SetDepthReadOnly(bool bReadOnly)
{
  m_bDepthReadOnly = bReadOnly;
  if (m_bInFrame && !m_pOffscreen)
    SetBackBufferTargets();
}

void CD3D12Device::BindRootSignature()
{
  if (!m_bInFrame || !g_pRenderer->m_pDescriptors || !g_pRenderer->m_pPipeline)
    return;
  m_nStateEpoch++;
  ID3D12DescriptorHeap *pHeap = g_pRenderer->m_pDescriptors->GetHeap();
  m_pCmdList->SetDescriptorHeaps(1, &pHeap);
  m_pCmdList->SetGraphicsRootSignature(g_pRenderer->m_pPipeline->GetRootSignature());
  m_pCmdList->SetGraphicsRootDescriptorTable(2, g_pRenderer->m_pDescriptors->GetTableStart());
}

void CD3D12Device::Transition(ID3D12Resource *pRes, D3D12_RESOURCE_STATES Before, D3D12_RESOURCE_STATES After, UINT nSubresource)
{
  if (!m_bInFrame || !pRes)
    return;
  m_Barriers.Transition(pRes, Before, After, nSubresource);
  if (m_Barriers.GetMode() == Barriers::MODE_IMMEDIATE)
    FlushBarriers(false);
}

void CD3D12Device::TrackState(ID3D12Resource *pRes, D3D12_RESOURCE_STATES Initial, UINT nSubresources)
{
  if (pRes)
    m_Barriers.Register(pRes, Initial, nSubresources, pRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
}

void CD3D12Device::Require(ID3D12Resource *pRes, D3D12_RESOURCE_STATES After, UINT nSubresource)
{
  if (!m_bInFrame || !pRes)
    return;
  m_Barriers.Require(pRes, After, nSubresource);
  if (m_Barriers.GetMode() == Barriers::MODE_IMMEDIATE)
    FlushBarriers(false);
}

void CD3D12Device::CheckUntracked(ID3D12Resource *pRes, const char *szWhat)
{
  if (!m_bBarrierCheck || !pRes || !m_Barriers.IsRegistered(pRes))
    return;
  iLog->LogWarning("XRenderD3D12: barrier check (%s of %p, a resource whose state the device keeps)", szWhat, (void *)pRes);
  if (m_pBarrierLog)
  {
    fprintf(m_pBarrierLog.get(), "frame %d, %s of %p, a resource whose state the device keeps\n", (int)g_pRenderer->m_nFrames, szWhat, (void *)pRes);
    fflush(m_pBarrierLog.get());
  }
}

void CD3D12Device::UavBarrier(ID3D12Resource *pRes)
{
  if (!m_bInFrame || !pRes)
    return;
  m_Barriers.Uav(pRes);
  if (m_Barriers.GetMode() == Barriers::MODE_IMMEDIATE)
    FlushBarriers(false);
}

void CD3D12Device::UavBarrierAll()
{
  if (!m_bInFrame)
    return;
  m_Barriers.UavAll();
  if (m_Barriers.GetMode() == Barriers::MODE_IMMEDIATE)
    FlushBarriers(false);
}

void CD3D12Device::ResourceBarriers(UINT n, const D3D12_RESOURCE_BARRIER *pBarriers)
{
  if (!n || !pBarriers)
    return;
  if (!m_bInFrame)
  {
    // ReadBackTexture's list between frames: nothing is queued.
    m_pCmdList->ResourceBarrier(n, pBarriers);  // barriers flushed
    return;
  }
  // Queued with the rest (d3d12_BarrierBatch): merged with the transitions around them, given before the next work.
  m_Barriers.Barriers(pBarriers, n);
  if (m_Barriers.GetMode() == Barriers::MODE_IMMEDIATE)
    FlushBarriers(false);
}

void CD3D12Device::ResourceBarriersOn(ID3D12GraphicsCommandList *pList, UINT n, const D3D12_RESOURCE_BARRIER *pBarriers)
{
  if (pList == m_pCmdList.Get())
    ResourceBarriers(n, pBarriers);
  else if (pList && n && pBarriers)
    pList->ResourceBarrier(n, pBarriers);  // barriers flushed: another list's own
}

void CD3D12Device::TransitionOn(ID3D12GraphicsCommandList *pList, ID3D12Resource *pRes, D3D12_RESOURCE_STATES Before,
                                D3D12_RESOURCE_STATES After)
{
  if (pList == m_pCmdList.Get())
    Transition(pRes, Before, After);
  else if (pList && pRes)
  {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = pRes;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = Before;
    b.Transition.StateAfter = After;
    pList->ResourceBarrier(1, &b);  // barriers flushed: another list's own
  }
}

void CD3D12Device::UavBarrierAllOn(ID3D12GraphicsCommandList *pList)
{
  if (pList == m_pCmdList.Get())
    UavBarrierAll();
  else if (pList)
  {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    pList->ResourceBarrier(1, &b);  // barriers flushed: another list's own
  }
}

void CD3D12Device::RawBarrier(ID3D12Resource *pRes, D3D12_RESOURCE_STATES Before, D3D12_RESOURCE_STATES After, UINT nSubresource)
{
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = pRes;
  b.Transition.Subresource = nSubresource;
  b.Transition.StateBefore = Before;
  b.Transition.StateAfter = After;
  ResourceBarriers(1, &b);
}

void CD3D12Device::CopyResource(ID3D12Resource *pDst, ID3D12Resource *pSrc)
{
  if (!m_bInFrame || !pDst || !pSrc)
    return;
  FlushBarriers();
  m_nStateEpoch++;  // as GetCmdList
  m_pCmdList->CopyResource(pDst, pSrc);  // barriers flushed
}

void CD3D12Device::CopyBufferRegion(ID3D12Resource *pDst, UINT64 nDstOffset, ID3D12Resource *pSrc, UINT64 nSrcOffset, UINT64 nBytes)
{
  if (!m_bInFrame || !pDst || !pSrc)
    return;
  FlushBarriers();
  m_nStateEpoch++;
  m_pCmdList->CopyBufferRegion(pDst, nDstOffset, pSrc, nSrcOffset, nBytes);  // barriers flushed
}

void CD3D12Device::ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE hRTV, const float Color[4])
{
  if (!m_bInFrame || !hRTV.ptr)
    return;
  // A bound target in its state (one not bound: the caller asked for RENDER_TARGET).
  FlushBarriersForDraw();
  m_nStateEpoch++;
  m_pCmdList->ClearRenderTargetView(hRTV, Color, 0, nullptr);  // barriers flushed
}

void CD3D12Device::OnFrameListExecuted()
{
  m_Barriers.OnListExecuted();
  LogBarrierProblems();
}

void CD3D12Device::LogBarrierProblems()
{
  const std::vector<Barriers::SProblem> Problems = m_Barriers.TakeProblems();
  if (!m_bBarrierCheck || Problems.empty())
    return;
  // Each problem once (by its resource, subresource, states and section), at most MAX_LOGGED of them.
  constexpr size_t MAX_LOGGED = 256;
  static std::set<std::tuple<int, ID3D12Resource *, UINT, UINT, UINT, const char *>> s_Logged;
  static const char *const szKinds[] = { "a transition's before is not the resource's state", "a transition to the state it names as before",
                                         "Require of a resource not registered", "a subresource beyond the resource's",
                                         "a write state with another state", "barriers queued when the list was executed",
                                         "Assume of a resource with a queued transition",
                                         "a transition naming its before of a resource whose state the device keeps (Require it)" };
  // WKPDID_D3DDebugObjectNameW: the name SetName gave (with d3d12_Debug or d3d12_Dred).
  static const GUID NAME = { 0x4cca5fd8, 0x921f, 0x42c8, { 0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41 } };
  for (const Barriers::SProblem &p : Problems)
  {
    if (s_Logged.size() >= MAX_LOGGED || !s_Logged.insert({ (int)p.eKind, p.pRes, p.nSub, (UINT)p.Expected, (UINT)p.Got, p.szContext }).second)
      continue;
    char szName[96] = "unnamed";
    wchar_t wszName[96] = {};
    UINT nBytes = sizeof(wszName) - sizeof(wchar_t);
    if (p.pRes && SUCCEEDED(p.pRes->GetPrivateData(NAME, &nBytes, wszName)))
      WideCharToMultiByte(CP_UTF8, 0, wszName, -1, szName, sizeof(szName), nullptr, nullptr);
    char szLine[512];
    snprintf(szLine, sizeof(szLine), "%s: %s: %s %p, subresource %d, tracked 0x%X, named 0x%X", p.szContext ? p.szContext : "?",
             p.eKind < std::size(szKinds) ? szKinds[p.eKind] : "?", szName, (void *)p.pRes, p.nSub == Barriers::ALL ? -1 : (int)p.nSub,
             (unsigned)p.Expected, (unsigned)p.Got);
    iLog->LogWarning("XRenderD3D12: barrier check (%s)", szLine);
    if (m_pBarrierLog)
      fprintf(m_pBarrierLog.get(), "frame %d, %s\n", (int)g_pRenderer->m_nFrames, szLine);
  }
  if (m_pBarrierLog)
    fflush(m_pBarrierLog.get());
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::SceneRTV(int n) const
{
  D3D12_CPU_DESCRIPTOR_HANDLE h = m_pRTVHeap->GetCPUDescriptorHandleForHeapStart();
  h.ptr += (D3D12_BACKBUFFERS + n) * m_nRTVSize;
  return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::SceneDSV() const
{
  D3D12_CPU_DESCRIPTOR_HANDLE h = m_pDSVHeap->GetCPUDescriptorHandleForHeapStart();
  h.ptr += m_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::ReadOnlyDSV(bool bScene) const
{
  D3D12_CPU_DESCRIPTOR_HANDLE h = m_pDSVHeap->GetCPUDescriptorHandleForHeapStart();
  h.ptr += (bScene ? 3 : 2) * m_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE CD3D12Device::MsaaDSV(bool bReadOnly) const
{
  D3D12_CPU_DESCRIPTOR_HANDLE h = m_pDSVHeap->GetCPUDescriptorHandleForHeapStart();
  h.ptr += (bReadOnly ? 5 : 4) * m_pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  return h;
}

bool CD3D12Device::SetSceneSize(int nWidth, int nHeight, DXGI_FORMAT ColorFormat, DXGI_FORMAT OutputFormat)
{
  if (nWidth <= 0 || nHeight <= 0)
  {
    ReleaseSceneTargets();
    return true;
  }
  if (m_pSceneColor && nWidth == m_nSceneWidth && nHeight == m_nSceneHeight && m_nSceneOutputWidth == m_nWidth &&
      m_nSceneOutputHeight == m_nHeight && ColorFormat == m_SceneColorFormat && OutputFormat == m_SceneOutputFormat)
    return true;
  ReleaseSceneTargets();
  if (!m_pDevice)
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = nWidth;
  Desc.Height = nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = 1;
  D3D12_CLEAR_VALUE Clear = {};
  bool bOk = true;
  Desc.Format = Clear.Format = ColorFormat;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  bOk = bOk && !Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, SCENE_READ, &Clear, ED3D12Memory::Committed,
                                      L"XRenderD3D12 scene colour", m_pSceneColor), "CreateResource (scene colour)");
  Desc.Format = Clear.Format = D3D12_VELOCITY_FORMAT;
  bOk = bOk && !Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, SCENE_READ, &Clear, ED3D12Memory::Committed,
                                      L"XRenderD3D12 scene motion vectors", m_pSceneVelocity), "CreateResource (scene motion vectors)");
  Desc.Format = Clear.Format = D3D12_UPSCALE_DEPTH_FORMAT;
  Clear.Color[0] = 1.0f;
  bOk = bOk && !Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, SCENE_READ, &Clear, ED3D12Memory::Committed,
                                      L"XRenderD3D12 upscaler depth", m_pUpscaleDepth), "CreateResource (upscaler depth)");
  Desc.Format = DXGI_FORMAT_R32_TYPELESS;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  Clear.Format = D3D12_SCENE_DEPTH_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  bOk = bOk && !Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, SCENE_READ, &Clear, ED3D12Memory::Committed,
                                      L"XRenderD3D12 scene depth", m_pSceneDepth), "CreateResource (scene depth)");
  Desc.Width = m_nWidth;
  Desc.Height = m_nHeight;
  Desc.Format = OutputFormat;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  bOk = bOk && !Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, ED3D12Memory::Committed,
                                      L"XRenderD3D12 upscaler output", m_pSceneOutput), "CreateResource (upscaler output)");
  if (!bOk)
  {
    ReleaseSceneTargets();
    return false;
  }
  for (ID3D12Resource *p : { m_pSceneColor.Get(), m_pSceneVelocity.Get(), m_pUpscaleDepth.Get(), m_pSceneDepth.Get() })
    TrackState(p, SCENE_READ);
  TrackState(m_pSceneOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  m_pDevice->CreateRenderTargetView(m_pSceneColor.Get(), nullptr, SceneRTV(0));
  m_pDevice->CreateRenderTargetView(m_pSceneVelocity.Get(), nullptr, SceneRTV(1));
  m_pDevice->CreateRenderTargetView(m_pUpscaleDepth.Get(), nullptr, SceneRTV(2));
  D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
  View.Format = D3D12_SCENE_DEPTH_FORMAT;
  View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
  m_pDevice->CreateDepthStencilView(m_pSceneDepth.Get(), &View, SceneDSV());
  View.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
  m_pDevice->CreateDepthStencilView(m_pSceneDepth.Get(), &View, ReadOnlyDSV(true));
  m_nSceneWidth = nWidth;
  m_nSceneHeight = nHeight;
  m_nSceneOutputWidth = m_nWidth;
  m_nSceneOutputHeight = m_nHeight;
  m_SceneColorFormat = ColorFormat;
  m_SceneOutputFormat = OutputFormat;
  return true;
}

void CD3D12Device::ReleaseSceneTargets()
{
  EndScene();
  DeferredRelease(m_pSceneColor);
  DeferredRelease(m_pSceneVelocity);
  DeferredRelease(m_pUpscaleDepth);
  DeferredRelease(m_pSceneDepth);
  DeferredRelease(m_pSceneOutput);
  m_nSceneWidth = m_nSceneHeight = 0;
  m_nSceneOutputWidth = m_nSceneOutputHeight = 0;
}

void CD3D12Device::BeginScene()
{
  if (!m_bInFrame || m_bInScene || !m_pSceneColor)
    return;
  EndOffscreen();
  for (ID3D12Resource *p : { m_pSceneColor.Get(), m_pSceneVelocity.Get(), m_pUpscaleDepth.Get() })
    Require(p, D3D12_RESOURCE_STATE_RENDER_TARGET);
  Require(m_pSceneDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  m_bInScene = true;
  SetBackBufferTargets();
}

void CD3D12Device::EndScene()
{
  if (!m_bInScene)
    return;
  m_bInScene = false;
  if (!m_bInFrame)
    return;
  EndOffscreen();
  // Shader resources for the upscaler (from where the scene's passes left them).
  for (ID3D12Resource *p : { m_pSceneColor.Get(), m_pSceneVelocity.Get(), m_pUpscaleDepth.Get(), m_pSceneDepth.Get() })
    Require(p, SCENE_READ);
  SetBackBufferTargets();
}

void CD3D12Device::ClearVelocity()
{
  static const float Zero[4] = {};
  if (m_bInFrame && m_bInScene)
    ClearRenderTargetView(SceneRTV(1), Zero);
}

bool CD3D12Device::SetHdrTarget(bool bOn)
{
  if (!bOn || (m_pHdrColor && (m_pHdrColor->GetDesc().Width != (UINT64)m_nWidth || m_pHdrColor->GetDesc().Height != (UINT)m_nHeight)))
  {
    EndHdr();
    DeferredRelease(m_pHdrColor);
  }
  if (!bOn || m_pHdrColor)
    return true;
  if (!m_pDevice)
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = m_nWidth;
  Desc.Height = m_nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = D3D12_HDR_FORMAT;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_HDR_FORMAT;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, SCENE_READ, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 HDR colour", m_pHdrColor), "CreateResource (HDR colour)"))
    return false;
  TrackState(m_pHdrColor.Get(), SCENE_READ);
  m_pDevice->CreateRenderTargetView(m_pHdrColor.Get(), nullptr, SceneRTV(3));
  return true;
}

void CD3D12Device::BeginHdr()
{
  if (!m_bInFrame || m_bInHdr || m_bInScene || !m_pHdrColor)
    return;
  EndOffscreen();
  Require(m_pHdrColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  m_bInHdr = true;
  SetBackBufferTargets();
}

void CD3D12Device::EndHdr()
{
  if (!m_bInHdr)
    return;
  m_bInHdr = false;
  if (!m_bInFrame)
    return;
  EndOffscreen();
  Require(m_pHdrColor.Get(), SCENE_READ);
  SetBackBufferTargets();
}

bool CD3D12Device::SetMsaaTargets(int nSamples, DXGI_FORMAT ColorFormat)
{
  if (m_pMsaaColor && nSamples == m_nMsaaSamples && ColorFormat == m_MsaaColorFormat && m_pMsaaColor->GetDesc().Width == (UINT64)m_nWidth &&
      m_pMsaaColor->GetDesc().Height == (UINT)m_nHeight)
    return true;
  if (m_pMsaaColor)
  {
    EndMsaa();
    DeferredRelease(m_pMsaaColor);
    DeferredRelease(m_pMsaaDepth);
    DeferredRelease(m_pMsaaAmbient);
    m_nMsaaSamples = 0;
    m_MsaaColorFormat = DXGI_FORMAT_UNKNOWN;
  }
  if (nSamples <= 1)
    return true;
  if (!m_pDevice || m_nWidth <= 0 || m_nHeight <= 0)
    return false;
  // The count for every target the draws may have bound (the null ones too), a resolve of the colour and
  // the ambient light by the GPU's ResolveSubresource.
  const auto Supports = [&](DXGI_FORMAT Format, bool bResolve)
  {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS Levels = {};
    Levels.Format = Format;
    Levels.SampleCount = (UINT)nSamples;
    if (FAILED(m_pDevice->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &Levels, sizeof(Levels))) || !Levels.NumQualityLevels)
      return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support = { Format };
    return !bResolve || (SUCCEEDED(m_pDevice->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &Support, sizeof(Support))) &&
                         (Support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE));
  };
  if (!Supports(ColorFormat, true) || !Supports(D3D12_AMBIENT_FORMAT, true) || !Supports(D3D12_DEPTH_FORMAT, false) ||
      !Supports(D3D12_VELOCITY_FORMAT, false) || !Supports(D3D12_UPSCALE_DEPTH_FORMAT, false))
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = m_nWidth;
  Desc.Height = m_nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.SampleDesc.Count = (UINT)nSamples;
  Desc.Format = ColorFormat;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = ColorFormat;
  bool bOk = SUCCEEDED(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &Clear, ED3D12Memory::Committed,
                                      L"XRenderD3D12 MSAA colour", m_pMsaaColor));
  Desc.Format = Clear.Format = D3D12_AMBIENT_FORMAT;
  bOk = bOk && SUCCEEDED(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &Clear, ED3D12Memory::Committed,
                                        L"XRenderD3D12 MSAA ambient light", m_pMsaaAmbient));
  // Typeless as the depth buffer: read by the resolve (Msaa.cpp).
  Desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  Clear.Format = D3D12_DEPTH_FORMAT;
  Clear.DepthStencil.Depth = 1.0f;
  bOk = bOk && SUCCEEDED(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &Clear, ED3D12Memory::Committed,
                                        L"XRenderD3D12 MSAA depth", m_pMsaaDepth));
  if (!bOk)
  {
    iLog->LogError("XRenderD3D12: MSAA %dx: its targets at %d x %d not made", nSamples, m_nWidth, m_nHeight);
    m_pMsaaColor.Reset();
    m_pMsaaAmbient.Reset();
    m_pMsaaDepth.Reset();
    return false;
  }
  TrackState(m_pMsaaColor.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  TrackState(m_pMsaaAmbient.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  TrackState(m_pMsaaDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  m_pDevice->CreateRenderTargetView(m_pMsaaColor.Get(), nullptr, SceneRTV(8));
  m_pDevice->CreateRenderTargetView(m_pMsaaAmbient.Get(), nullptr, SceneRTV(9));
  D3D12_DEPTH_STENCIL_VIEW_DESC View = {};
  View.Format = D3D12_DEPTH_FORMAT;
  View.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
  m_pDevice->CreateDepthStencilView(m_pMsaaDepth.Get(), &View, MsaaDSV(false));
  View.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
  m_pDevice->CreateDepthStencilView(m_pMsaaDepth.Get(), &View, MsaaDSV(true));
  m_nMsaaSamples = nSamples;
  m_MsaaColorFormat = ColorFormat;
  m_nMsaaGeneration++;
  return true;
}

void CD3D12Device::BeginMsaa()
{
  if (!m_bInFrame || m_bInMsaa || m_bInScene || !m_pMsaaColor)
    return;
  EndOffscreen();
  m_bInMsaa = true;
  if (m_hAmbientRTV.ptr)
  {
    static const float Zero[4] = {};
    Require(m_pMsaaAmbient.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    ClearRenderTargetView(SceneRTV(9), Zero);
  }
  SetBackBufferTargets();
}

void CD3D12Device::EndMsaa()
{
  if (!m_bInMsaa)
    return;
  if (m_bInFrame && m_hAmbientRTV.ptr && m_pAmbientResource)
    ResolveInto(m_pAmbientResource, D3D12_RESOURCE_STATE_RENDER_TARGET, m_pMsaaAmbient.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_AMBIENT_FORMAT);
  m_bInMsaa = false;
  if (!m_bInFrame)
    return;
  EndOffscreen();
  SetBackBufferTargets();
}

void CD3D12Device::ResolveInto(ID3D12Resource *pDst, D3D12_RESOURCE_STATES DstState, ID3D12Resource *pSrc, D3D12_RESOURCE_STATES SrcState,
                               DXGI_FORMAT Format)
{
  if (!m_bInFrame || !pDst || !pSrc)
    return;
  RequireOr(pDst, DstState, D3D12_RESOURCE_STATE_RESOLVE_DEST);
  RequireOr(pSrc, SrcState, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  FlushBarriers();
  m_pCmdList->ResolveSubresource(pDst, 0, pSrc, 0, Format);  // barriers flushed
  RequireOr(pSrc, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, SrcState);
  RequireOr(pDst, D3D12_RESOURCE_STATE_RESOLVE_DEST, DstState);
}

void CD3D12Device::BindMsaaResolveTarget(bool bColor)
{
  if (!m_bInFrame)
    return;
  m_nStateEpoch++;
  EndOffscreen();
  m_Bound.Clear();
  if (bColor)
  {
    const D3D12_CPU_DESCRIPTOR_HANDLE hRTV = m_bInHdr ? SceneRTV(3) : GetBackBufferRTV();
    m_pCmdList->OMSetRenderTargets(1, &hRTV, FALSE, nullptr);
    m_Bound.Add(m_bInHdr ? m_pHdrColor.Get() : GetBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  }
  else
  {
    const D3D12_CPU_DESCRIPTOR_HANDLE hDSV = GetDSV();
    m_pCmdList->OMSetRenderTargets(0, nullptr, FALSE, &hDSV);
    m_Bound.Add(m_pDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  }
  const D3D12_VIEWPORT vp = { 0, 0, (float)m_nWidth, (float)m_nHeight, 0, 1 };
  const D3D12_RECT rc = { 0, 0, m_nWidth, m_nHeight };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

bool CD3D12Device::CreateLayer()
{
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = m_nWidth;
  Desc.Height = m_nHeight;
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = D3D12_BACKBUFFER_FORMAT;
  Desc.SampleDesc.Count = 1;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  // The frame target is cleared to any colour, as a swap chain's buffer: no clear value.
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, ED3D12Memory::Committed,
                            L"XRenderD3D12 frame target", m_pFrame), "CreateResource (frame target)"))
    return false;
  Desc.Format = D3D12_HIGHLIGHT_FORMAT;
  D3D12_CLEAR_VALUE Clear = {};
  Clear.Format = D3D12_HIGHLIGHT_FORMAT;
  Clear.Color[0] = Clear.Color[1] = Clear.Color[2] = 1;
  Clear.Color[3] = -1;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &Clear, ED3D12Memory::Committed,
                            L"XRenderD3D12 highlight layer", m_pHighlight), "CreateResource (highlight layer)"))
  {
    m_pFrame.Reset();
    return false;
  }
  m_pDevice->CreateRenderTargetView(m_pFrame.Get(), nullptr, SceneRTV(4));
  m_pDevice->CreateRenderTargetView(m_pHighlight.Get(), nullptr, SceneRTV(5));
  TrackState(m_pFrame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  TrackState(m_pHighlight.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  return true;
}

void CD3D12Device::BindHighlight(bool bOn)
{
  if (!m_bInFrame || !m_pHighlight || bOn == m_bHighlightBound)
    return;
  m_nStateEpoch++;
  m_bHighlightBound = bOn;
  if (!bOn)
  {
    Require(m_pHighlight.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    SetBackBufferTargets();
    return;
  }
  EndOffscreen();
  Require(m_pHighlight.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  const D3D12_CPU_DESCRIPTOR_HANDLE hRTV[2] = { GetBackBufferRTV(), SceneRTV(5) };
  m_pCmdList->OMSetRenderTargets(2, hRTV, FALSE, nullptr);
  m_Bound.Clear();
  m_Bound.Add(GetBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  m_Bound.Add(m_pHighlight.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  const D3D12_VIEWPORT vp = { 0, 0, (float)m_nWidth, (float)m_nHeight, 0, 1 };
  const D3D12_RECT rc = { 0, 0, m_nWidth, m_nHeight };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

void CD3D12Device::BeginOutput()
{
  if (!m_bInFrame || !m_pFrame || m_bOutput)
    return;
  m_nStateEpoch++;
  EndScene();
  EndHdr();
  EndOffscreen();
  BindHighlight(false);
  // The output pass reads the frame and the highlights and writes the swap chain's buffer.
  Require(m_pFrame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Require(m_pHighlight.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  BindSwapBuffer();
}

ID3D12Resource *CD3D12Device::BeginSdrOutput()
{
  if (!m_bInFrame || m_bOutput || m_SwapChainFormat != D3D12_BACKBUFFER_FORMAT)
    return nullptr;
  ID3D12Resource *pSwapBuffer = m_pBackBuffers[m_nBackBuffer].Get();
  if (!m_pFrame && !m_pSdrFrame)
  {
    D3D12_RESOURCE_DESC Desc = pSwapBuffer->GetDesc();
    Desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, ED3D12Memory::Committed,
                              L"XRenderD3D12 frame for the gamma", m_pSdrFrame), "CreateResource (frame for the gamma)"))
      return nullptr;
    TrackState(m_pSdrFrame.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
  }
  m_nStateEpoch++;
  EndScene();
  EndHdr();
  EndOffscreen();
  BindHighlight(false);
  ID3D12Resource *pFrame = m_pFrame ? m_pFrame.Get() : m_pSdrFrame.Get();
  if (!m_pFrame)
  {
    Require(pSwapBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Require(pFrame, D3D12_RESOURCE_STATE_COPY_DEST);
    CopyResource(pFrame, pSwapBuffer);
    m_bSdrFrame = true;
  }
  Require(pFrame, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  BindSwapBuffer();
  return pFrame;
}

void CD3D12Device::BindSwapBuffer()
{
  Require(m_pBackBuffers[m_nBackBuffer].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  m_bOutput = true;
  const D3D12_CPU_DESCRIPTOR_HANDLE hRTV = SwapChainRTV();
  m_pCmdList->OMSetRenderTargets(1, &hRTV, FALSE, nullptr);
  m_Bound.Clear();
  m_Bound.Add(m_pBackBuffers[m_nBackBuffer].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  const D3D12_VIEWPORT vp = { 0, 0, (float)m_nWidth, (float)m_nHeight, 0, 1 };
  const D3D12_RECT rc = { 0, 0, m_nWidth, m_nHeight };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

namespace
{

//! Windows' SDR white level of the display whose GDI name is szDevice, in nits; 0 if unknown.
float SdrWhiteNits(const wchar_t *szDevice)
{
  std::vector<DISPLAYCONFIG_PATH_INFO> Paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> Modes;
  LONG nResult = ERROR_INSUFFICIENT_BUFFER;
  // The configuration may change between the two calls.
  for (int nTry = 0; nTry < 3 && nResult == ERROR_INSUFFICIENT_BUFFER; nTry++)
  {
    UINT32 nPaths = 0, nModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS)
      return 0;
    Paths.resize(nPaths);
    Modes.resize(nModes);
    nResult = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, Paths.data(), &nModes, Modes.data(), nullptr);
    Paths.resize(nPaths);
  }
  if (nResult != ERROR_SUCCESS)
    return 0;
  for (const DISPLAYCONFIG_PATH_INFO &Path : Paths)
  {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME Source = {};
    Source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    Source.header.size = sizeof(Source);
    Source.header.adapterId = Path.sourceInfo.adapterId;
    Source.header.id = Path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&Source.header) != ERROR_SUCCESS || wcscmp(Source.viewGdiDeviceName, szDevice) != 0)
      continue;
    DISPLAYCONFIG_SDR_WHITE_LEVEL White = {};
    White.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    White.header.size = sizeof(White);
    White.header.adapterId = Path.targetInfo.adapterId;
    White.header.id = Path.targetInfo.id;
    // 1000 is 80 nits.
    if (DisplayConfigGetDeviceInfo(&White.header) == ERROR_SUCCESS)
      return White.SDRWhiteLevel * 80.0f / 1000.0f;
  }
  return 0;
}

}

const SDisplayInfo &CD3D12Device::GetDisplayInfo()
{
  if (!m_pFactory || !m_pDevice)
    return m_Display;
  // The checks are cheap (DXGI's factory's state, the window's monitor); the lookup is not (0.14-0.18 ms: the outputs'
  // descriptions, the display configuration's paths): only on the events of DisplayPoll.h.
  const HMONITOR hMonitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST);
  const uint64 nNow = GetTickCount64();
  const bool bCurrent = m_pFactory->IsCurrent() != FALSE;
  if (!DisplayPoll::Needed(m_DisplayLast, bCurrent, (uintptr_t)hMonitor, m_bDisplayAppActive, nNow))
    return m_Display;
  const double fStart = NowMs();
  // A stale factory's adapters and outputs keep the old state: a new one (the swap chain stays).
  if (!bCurrent)
  {
    ComPtr<IDXGIFactory4> pFactory;
    if (SUCCEEDED(CreateDXGIFactory2(m_nFactoryFlags, IID_PPV_ARGS(&pFactory))))
      m_pFactory = pFactory;
  }
  m_DisplayLast.bHave = true;
  m_DisplayLast.bStale = false;
  m_DisplayLast.nMonitor = (uintptr_t)hMonitor;
  m_DisplayLast.nTimeMs = nNow;
  LookUpDisplay(hMonitor);
  m_nDisplayLookups++;
  m_fDisplayLookupMs += NowMs() - fStart;
  return m_Display;
}

void CD3D12Device::LookUpDisplay(HMONITOR hMonitor)
{
  m_Display = SDisplayInfo();
  ComPtr<IDXGIAdapter1> pAdapter;
  if (SUCCEEDED(m_pFactory->EnumAdapterByLuid(m_pDevice->GetAdapterLuid(), IID_PPV_ARGS(&pAdapter))) && LookUpDisplay(hMonitor, pAdapter.Get()))
    return;
  // The window's monitor on another adapter: a laptop's built-in display, a cable in the motherboard's port.
  for (UINT i = 0; SUCCEEDED(m_pFactory->EnumAdapters1(i, &pAdapter)); i++)
  {
    if (LookUpDisplay(hMonitor, pAdapter.Get()))
      return;
  }
}

bool CD3D12Device::LookUpDisplay(HMONITOR hMonitor, IDXGIAdapter1 *pAdapter)
{
  ComPtr<IDXGIOutput> pOutput;
  for (UINT i = 0; SUCCEEDED(pAdapter->EnumOutputs(i, &pOutput)); i++)
  {
    ComPtr<IDXGIOutput6> pOutput6;
    DXGI_OUTPUT_DESC1 Desc;
    if (FAILED(pOutput.As(&pOutput6)) || FAILED(pOutput6->GetDesc1(&Desc)) || Desc.Monitor != hMonitor)
      continue;
    m_Display.bHdr = Desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    m_Display.fMaxNits = Desc.MaxLuminance;
    m_Display.fMaxFullFrameNits = Desc.MaxFullFrameLuminance;
    m_Display.fMinNits = Desc.MinLuminance;
    m_Display.fSdrWhiteNits = SdrWhiteNits(Desc.DeviceName);
    WideCharToMultiByte(CP_UTF8, 0, Desc.DeviceName, -1, m_Display.szName, sizeof(m_Display.szName), nullptr, nullptr);
    return true;
  }
  return false;
}

bool CD3D12Device::SetOutput(EDisplayOutput Output, bool bLayer, float fPeakNits, float fFrameAverageNits)
{
  if (!m_pSwapChain || m_bInFrame)
    return false;
  bLayer = bLayer || Output != EDisplayOutput::Sdr;
  const bool bRefused = m_OutputRefused.Is((int)Output, m_DisplayLast.nMonitor);
  if (bRefused)
    Output = EDisplayOutput::Sdr;
  else
    m_OutputRefused = {};
  const DXGI_FORMAT Format = Output == EDisplayOutput::Hdr10 ? D3D12_HDR10_FORMAT : Output == EDisplayOutput::ScRgb ? D3D12_SCRGB_FORMAT : D3D12_BACKBUFFER_FORMAT;
  const DXGI_COLOR_SPACE_TYPE ColorSpace = Output == EDisplayOutput::Hdr10 ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 :
                                           Output == EDisplayOutput::ScRgb ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  bool bOk = true;
  if (Format != m_SwapChainFormat || bLayer != m_bLayer)
  {
    WaitForGPU();
    ReleaseSwapChainBuffers();
    m_bLayer = bLayer;
    if (Format != m_SwapChainFormat)
    {
      const auto Resize = [this](DXGI_FORMAT f)
      {
        return !Failed(m_pSwapChain->ResizeBuffers(D3D12_BACKBUFFERS, m_nWidth, m_nHeight, f, SwapChainFlags()),
                       "IDXGISwapChain::ResizeBuffers (output)");
      };
      UINT nSupport = 0;
      bOk = Resize(Format) && SUCCEEDED(m_pSwapChain->CheckColorSpaceSupport(ColorSpace, &nSupport)) &&
            (nSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) && SUCCEEDED(m_pSwapChain->SetColorSpace1(ColorSpace));
      m_SwapChainFormat = Format;
      m_Output = Output;
      if (!bOk && Format != D3D12_BACKBUFFER_FORMAT)
      {
        // Back to SDR.
        m_OutputRefused = { (int)Output, m_DisplayLast.nMonitor };
        Resize(D3D12_BACKBUFFER_FORMAT);
        m_pSwapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        m_SwapChainFormat = D3D12_BACKBUFFER_FORMAT;
        m_Output = EDisplayOutput::Sdr;
      }
      m_fMetadataPeak = m_fMetadataFrameAverage = -1;
    }
    if (!CreateSwapChainBuffers())
      return false;
  }
  // HDR10's metadata: the mastering display Rec. 2020 with the peak, the content up to the peak.
  // Only an HDR10 swap chain has it.
  ComPtr<IDXGISwapChain4> pSwapChain4;
  const float fPeak = m_Output == EDisplayOutput::Hdr10 ? fPeakNits : 0, fFrameAverage = m_Output == EDisplayOutput::Hdr10 ? fFrameAverageNits : 0;
  if ((fPeak != m_fMetadataPeak || fFrameAverage != m_fMetadataFrameAverage) && SUCCEEDED(m_pSwapChain.As(&pSwapChain4)))
  {
    m_fMetadataPeak = fPeak;
    m_fMetadataFrameAverage = fFrameAverage;
    if (m_Output == EDisplayOutput::Hdr10)
    {
      DXGI_HDR_METADATA_HDR10 Metadata = {};
      const auto Chromaticity = [](UINT16 xy[2], float x, float y)
      {
        xy[0] = (UINT16)lroundf(x * 50000);
        xy[1] = (UINT16)lroundf(y * 50000);
      };
      Chromaticity(Metadata.RedPrimary, 0.708f, 0.292f);
      Chromaticity(Metadata.GreenPrimary, 0.170f, 0.797f);
      Chromaticity(Metadata.BluePrimary, 0.131f, 0.046f);
      Chromaticity(Metadata.WhitePoint, 0.3127f, 0.3290f);
      Metadata.MaxMasteringLuminance = (UINT)lroundf(fPeak);
      Metadata.MinMasteringLuminance = 1;         // 0.0001 nits
      Metadata.MaxContentLightLevel = (UINT16)std::min(lroundf(fPeak), 65535L);
      Metadata.MaxFrameAverageLightLevel = (UINT16)std::min(lroundf(fFrameAverage), 65535L);
      pSwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(Metadata), &Metadata);
    }
    else
      pSwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
  }
  return bOk && !bRefused;
}

void CD3D12Device::OpenCmdList()
{
  m_pAllocators[m_nFrameSlot]->Reset();
  m_pCmdList->Reset(m_pAllocators[m_nFrameSlot].Get(), nullptr);
  m_nStateEpoch++;
  m_szDredSection = nullptr;
  // A new list has no targets bound.
  m_Bound.Clear();
  if (m_bInFrame)
    m_Barriers.OnListOpened();
}

void CD3D12Device::BeginFrame()
{
  if (m_bInFrame || !m_pDevice)
    return;
  {
    // The GPU still drawing the frame D3D12_FRAMES back.
    FRAME_PROFILER("CD3D12Device::BeginFrame:WaitForGpu", iSystem, PROFILE_RENDERER);
    const double fStart = NowMs();
    WaitForFence(m_nFrameFence[m_nFrameSlot]);
    m_fWaitMs = NowMs() - fStart;
  }
  ReadGpuTimes();
  ReadOcclusionResults();
  CollectGarbage();
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->BeginFrame(m_nFrameSlot);
  m_nBackBuffer = m_pSwapChain->GetCurrentBackBufferIndex();
  m_bSdrFrame = false;
  // The barriers' mode for the whole frame (nothing is queued between frames).
  m_Barriers.SetMode(m_nBarrierBatchWanted > 0 ? Barriers::MODE_BATCHED : Barriers::MODE_IMMEDIATE);
  m_bBarrierSections = m_nBarrierBatchWanted >= 2;
  if (m_bBarrierCheck != m_bBarrierCheckWanted)
  {
    m_bBarrierCheck = m_bBarrierCheckWanted;
    m_Barriers.SetCensus(
      m_bBarrierCheck, [](ID3D12Resource *p) { return p->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER; }, &BarrierCensusIdentity);
    // A before named of a resource the device keeps found too (only the others' are named).
    m_Barriers.SetTrackedBefores(m_bBarrierCheck);
    // The check's own file (the engine's log drops the renderer's lines once the game runs): a line when it is
    // turned on or off, then each problem.
    if (!m_pBarrierLog)
      m_pBarrierLog.reset(fopen("XRenderD3D12_barriers.txt", "w"));
    if (m_pBarrierLog)
    {
      fprintf(m_pBarrierLog.get(), "# d3d12_BarrierCheck %s at frame %d%s\n", m_bBarrierCheck ? "on" : "off", (int)g_pRenderer->m_nFrames,
              m_bBarrierCheck ? ": the transitions whose before is not the state the one before left (section, problem, resource, "
                                "subresource, the state kept, the before given)" : "");
      fflush(m_pBarrierLog.get());
    }
  }
  m_Barriers.ResetStats();
  m_bInFrame = true;
  m_bComputeAllocatorReset = false;
  OpenCmdList();
  GpuSection("other");
  if (m_pFrame)
  {
    // The swap chain's buffer is written only at the end (EndFrame). No highlights of the scene
    // yet.
    static const float NoHighlight[4] = { 1, 1, 1, -1 };
    Require(m_pFrame.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    Require(m_pHighlight.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    ClearRenderTargetView(SceneRTV(5), NoHighlight);
    Require(m_pHighlight.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }
  else
    Require(GetBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET);
  BindRootSignature();
  SetBackBufferTargets();
}

void CD3D12Device::EndFrame(bool bPresent, bool bVSync)
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  if (!m_bInFrame)
    return;
  EndScene();
  EndMsaa();
  EndHdr();
  EndOffscreen();
  BindHighlight(false);
  m_hAmbientRTV = {};
  m_pAmbientResource = nullptr;
  // What is queued before the last timestamp (its time the frame's last section's).
  FlushBarriers(false);
  // The timestamp that ends the frame's last section; all of them to the readback buffer.
  if (const int n = m_nGpuMarks[m_nFrameSlot]; n > 0)
  {
    const uint32 nFirst = m_nFrameSlot * GPU_MARKS;
    m_pCmdList->EndQuery(m_pTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, nFirst + n);
    m_GpuSections[m_nFrameSlot][n] = nullptr;
    m_nGpuMarks[m_nFrameSlot] = n + 1;
    m_pCmdList->ResolveQueryData(m_pTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, nFirst, n + 1, m_pTimestampReadback.Get(), sizeof(uint64) * nFirst);
  }
  // The compute lists resolved theirs (SubmitAsyncCompute).
  if (const int n = m_nOcclusions[m_nFrameSlot]; n > 0)
  {
    const uint32 nFirst = m_nFrameSlot * OCCLUSION_QUERIES;
    m_pCmdList->ResolveQueryData(m_pOcclusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, nFirst, n, m_pOcclusionReadback.Get(), sizeof(uint64) * nFirst);
  }
  ID3D12Resource *pSwapBuffer = m_pBackBuffers[m_nBackBuffer].Get();
  if (!m_pFrame || m_bOutput)
    Require(pSwapBuffer, D3D12_RESOURCE_STATE_PRESENT);
  else if (bPresent && m_SwapChainFormat == D3D12_BACKBUFFER_FORMAT)
  {
    // No output pass in SDR: the frame target as it is.
    Require(m_pFrame.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    Require(pSwapBuffer, D3D12_RESOURCE_STATE_COPY_DEST);
    CopyResource(pSwapBuffer, m_pFrame.Get());
    Require(pSwapBuffer, D3D12_RESOURCE_STATE_PRESENT);
  }
  // The frame target read between frames (ReadBackBuffer).
  if (m_pFrame)
    Require(m_pFrame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  m_bOutput = false;
  FlushBarriers(false);
  m_LastBarrierStats = m_Barriers.Stats();
  m_pCmdList->Close();
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->Flush();
  Execute(m_pQueue.Get(), m_pCmdList.Get());
  OnFrameListExecuted();
  HRESULT hr = S_OK;
  m_fPresentMs = 0;
  if (bPresent && !m_bRemovedReported)
  {
    FRAME_PROFILER("CD3D12Device::EndFrame:Present", iSystem, PROFILE_RENDERER);
    const double fStart = NowMs();
    hr = m_pSwapChain->Present(bVSync ? 1 : 0, !bVSync && m_bTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    WaitFrameLatency(bVSync);
    m_fPresentMs = NowMs() - fStart;
  }
  // A removed device, whether the frame was presented or not (a demo's frames need not be).
  ReportDeviceRemoved(hr, "the frame's end");
  // The frame's fence after its compute lists too (what they used goes with it).
  QueueWaitAsyncCompute();
  m_nFrameFence[m_nFrameSlot] = Signal();
  m_nFrameSlot = (m_nFrameSlot + 1) % D3D12_FRAMES;
  m_bInFrame = false;
  LogDebugMessages();
}

UINT CD3D12Device::SwapChainFlags() const
{
  return DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (m_bTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
}

void CD3D12Device::WaitFrameLatency(bool bVSync)
{
  // The object counts the frames that left the queue: taken once for each frame presented, also without the wait, else
  // the ones left over would let as many frames queue again once it waits.
  m_nPresentsOpen++;
  while (m_hFrameLatency && m_nPresentsOpen > 0 && WaitForSingleObject(m_hFrameLatency, bVSync && m_bLowLatency ? 100 : 0) == WAIT_OBJECT_0)
    m_nPresentsOpen--;
}

ID3D12GraphicsCommandList4 *CD3D12Device::BeginAsyncCompute(const char *szSection)
{
  if (!m_bInFrame || !m_pComputeList)
    return nullptr;
  // The slot's allocator once a frame: its earlier lists in this frame may still run.
  if (!m_bComputeAllocatorReset)
  {
    m_pComputeAllocators[m_nFrameSlot]->Reset();
    m_bComputeAllocatorReset = true;
  }
  m_pComputeList->Reset(m_pComputeAllocators[m_nFrameSlot].Get(), nullptr);
  if (m_nDred && szSection)
    DredMarker(m_pComputeList.Get(), szSection);
  int &n = m_nComputeLists[m_nFrameSlot];
  m_bComputeTimed = m_bGpuTiming && m_pComputeTimestamps && n < COMPUTE_LISTS;
  if (m_bComputeTimed)
  {
    m_pComputeList->EndQuery(m_pComputeTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (m_nFrameSlot * COMPUTE_LISTS + n) * 2);
    m_ComputeSections[m_nFrameSlot][n] = szSection;
  }
  return m_pComputeList.Get();
}

void CD3D12Device::SubmitAsyncCompute()
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  if (!m_bInFrame || !m_pComputeList)
    return;
  // The compute list's timestamps to the readback buffer by itself: the frame's list may run before it
  // is done.
  if (m_bComputeTimed)
  {
    int &n = m_nComputeLists[m_nFrameSlot];
    const UINT nQuery = (UINT)(m_nFrameSlot * COMPUTE_LISTS + n) * 2;
    m_pComputeList->EndQuery(m_pComputeTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, nQuery + 1);
    m_pComputeList->ResolveQueryData(m_pComputeTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, nQuery, 2, m_pComputeTimestampReadback.Get(),
                                     sizeof(uint64) * nQuery);
    n++;
    m_bComputeTimed = false;
  }
  m_pComputeList->Close();
  // The uploads so far, the compute list once they are done. The frame's list goes on: it runs after
  // these uploads anyway, and splitting it here would cost the GPU a pause between its two parts.
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->Flush();
  m_pQueue->Signal(m_pUploadFence.Get(), ++m_nUploadFence);
  m_pComputeQueue->Wait(m_pUploadFence.Get(), m_nUploadFence);
  Execute(m_pComputeQueue.Get(), m_pComputeList.Get());
  m_pComputeQueue->Signal(m_pComputeFence.Get(), ++m_nComputeFence);
  m_bComputePending = true;
}

void CD3D12Device::WaitAsyncCompute()
{
  if (!m_bInFrame || !m_bComputePending)
    return;
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  // The wait is a section of its own, then the one before goes on.
  const int nMarks = m_nGpuMarks[m_nFrameSlot];
  const char *szSection = nMarks > 0 ? m_GpuSections[m_nFrameSlot][nMarks - 1] : nullptr;
  FlushBarriers(false);
  GpuSection("ray scene");
  m_pCmdList->Close();
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->Flush();
  Execute(m_pQueue.Get(), m_pCmdList.Get());
  OnFrameListExecuted();
  QueueWaitAsyncCompute();
  ContinueCmdList();
  if (szSection)
    GpuSection(szSection);
}

void CD3D12Device::QueueWaitAsyncCompute()
{
  if (!m_bComputePending)
    return;
  m_pQueue->Wait(m_pComputeFence.Get(), m_nComputeFence);
  m_bComputePending = false;
}

void CD3D12Device::ContinueCmdList()
{
  m_pCmdList->Reset(m_pAllocators[m_nFrameSlot].Get(), nullptr);
  m_nStateEpoch++;
  m_szDredSection = nullptr;
  m_Barriers.OnListOpened();
  BindRootSignature();
  if (!m_pOffscreen)
  {
    SetBackBufferTargets();
    return;
  }
  // The off screen target as SetOffscreenTargets or SetShadowMapTarget bound it (and BindSecondTarget's; the bound
  // ones the same).
  const D3D12_CPU_DESCRIPTOR_HANDLE hRTVs[2] = { m_hOffscreenRTV, m_hOffscreenSecondRTV };
  m_pCmdList->OMSetRenderTargets(m_hOffscreenSecondRTV.ptr ? 2 : m_hOffscreenRTV.ptr ? 1 : 0, m_hOffscreenRTV.ptr ? hRTVs : nullptr, FALSE,
                                 m_hOffscreenDSV.ptr ? &m_hOffscreenDSV : nullptr);
  const D3D12_VIEWPORT vp = { 0, 0, (float)m_nOffscreenWidth, (float)m_nOffscreenHeight, 0, 1 };
  const D3D12_RECT rc = { 0, 0, m_nOffscreenWidth, m_nOffscreenHeight };
  m_pCmdList->RSSetViewports(1, &vp);
  m_pCmdList->RSSetScissorRects(1, &rc);
}

void CD3D12Device::FlushFrame()
{
  FUNCTION_PROFILER(iSystem, PROFILE_RENDERER);
  if (!m_bInFrame)
    return;
  // The GPU waits from the end of this list until the next one runs (at EndFrame or the next
  // flush, after the CPU's work in between): that is a section of its own, then the one before
  // goes on.
  const int nMarks = m_nGpuMarks[m_nFrameSlot];
  const char *szSection = nMarks > 0 ? m_GpuSections[m_nFrameSlot][nMarks - 1] : nullptr;
  FlushBarriers(false);
  GpuSection("flush");
  // The back buffer stays a render target across the two lists.
  m_pCmdList->Close();
  if (g_pRenderer->m_pUpload)
    g_pRenderer->m_pUpload->Flush();
  Execute(m_pQueue.Get(), m_pCmdList.Get());
  OnFrameListExecuted();
  QueueWaitAsyncCompute();
  WaitForFence(Signal());
  OpenCmdList();
  if (szSection)
    GpuSection(szSection);
  BindRootSignature();
  SetBackBufferTargets();
}

void CD3D12Device::GpuSection(const char *szSection)
{
  // d3d12_BarrierBatch 2: what is queued in the section before, as the barriers given at once were.
  if (m_bBarrierSections && m_bInFrame)
    FlushBarriers(false);
  m_Barriers.SetContext(szSection);
  if (m_nDred && m_bInFrame && szSection != m_szDredSection)
  {
    DredMarker(m_pCmdList.Get(), szSection);
    m_szDredSection = szSection;
  }
  int &n = m_nGpuMarks[m_nFrameSlot];
  if (!m_bInFrame || !m_bGpuTiming || !m_pTimestamps || n >= GPU_MARKS - 1 || (n > 0 && m_GpuSections[m_nFrameSlot][n - 1] == szSection))
    return;
  m_pCmdList->EndQuery(m_pTimestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, m_nFrameSlot * GPU_MARKS + n);
  m_GpuSections[m_nFrameSlot][n++] = szSection;
}

void CD3D12Device::ReadGpuTimes()
{
  const int nCompute = m_nComputeLists[m_nFrameSlot];
  m_nComputeLists[m_nFrameSlot] = 0;
  const int n = m_nGpuMarks[m_nFrameSlot];
  m_nGpuMarks[m_nFrameSlot] = 0;
  if (n < 2)
    return;
  const auto Add = [](std::vector<std::pair<const char *, double>> &Times, const char *szSection, double fMs)
  {
    auto It = std::find_if(Times.begin(), Times.end(), [szSection](const auto &e) { return strcmp(e.first, szSection) == 0; });
    if (It == Times.end())
      Times.emplace_back(szSection, fMs);
    else
      It->second += fMs;
  };
  if (nCompute > 0)
  {
    const size_t nFirst = (size_t)m_nFrameSlot * COMPUTE_LISTS * 2;
    const D3D12_RANGE Range = { sizeof(uint64) * nFirst, sizeof(uint64) * (nFirst + nCompute * 2) };
    const uint64 *pTicks = nullptr;
    if (SUCCEEDED(m_pComputeTimestampReadback->Map(0, &Range, (void **)&pTicks)))
    {
      pTicks += nFirst;
      for (int i = 0; i < nCompute; i++)
        Add(m_ComputeGpuTimes, m_ComputeSections[m_nFrameSlot][i],
            pTicks[i * 2 + 1] > pTicks[i * 2] ? (double)(pTicks[i * 2 + 1] - pTicks[i * 2]) * m_fComputeTimestampMs : 0.0);
      const D3D12_RANGE Written = {};
      m_pComputeTimestampReadback->Unmap(0, &Written);
    }
  }
  const size_t nFirst = (size_t)m_nFrameSlot * GPU_MARKS;
  const D3D12_RANGE Range = { sizeof(uint64) * nFirst, sizeof(uint64) * (nFirst + n) };
  const uint64 *pTicks = nullptr;
  if (FAILED(m_pTimestampReadback->Map(0, &Range, (void **)&pTicks)))
    return;
  pTicks += nFirst;
  for (int i = 0; i + 1 < n; i++)
  {
    Add(m_GpuTimes, m_GpuSections[m_nFrameSlot][i], pTicks[i + 1] > pTicks[i] ? (double)(pTicks[i + 1] - pTicks[i]) * m_fTimestampMs : 0.0);
  }
  const D3D12_RANGE Written = {};
  m_pTimestampReadback->Unmap(0, &Written);
  m_nGpuTimedFrames++;
}

bool CD3D12Device::GetMemoryStats(SD3D12MemoryStats &Out, bool bHeaps) const
{
  Out = SD3D12MemoryStats();
  if (!m_pAllocator)
    return false;
  // The allocator's budget is DXGI's as of its last refresh: refreshed here, as the overlay reads it twice a second.
  m_pAllocator->SetCurrentFrameIndex((UINT)m_nNextFence);
  ReadMemoryStats(*m_pAllocator.Get(), Out, bHeaps);
  return true;
}

bool CD3D12Device::DumpMemory(const char *szPath) const
{
  if (!m_pAllocator)
    return false;
  const std::string Json = MemoryStatsJson(*m_pAllocator.Get());
  if (Json.empty())
    return false;
  FILE *pFile = fopen(szPath, "wb");
  if (!pFile)
    return false;
  const bool bOk = fwrite(Json.data(), 1, Json.size(), pFile) == Json.size();
  return fclose(pFile) == 0 && bOk;
}

void CD3D12Device::LogMemory(const char *szWhen, bool bNames) const
{
  SD3D12MemoryStats Stats;
  if (!GetMemoryStats(Stats, true))
    return;
  std::string Names;
  if (bNames && Stats.nAllocations)
  {
    int nShown = 0;
    for (const auto &[Name, n] : LiveAllocationNames(*m_pAllocator.Get()))
    {
      if (nShown++ == 12)
      {
        Names += ", ...";
        break;
      }
      Names += (Names.empty() ? ": " : ", ") + std::to_string(n) + " x '" + Name + "'";
    }
  }
  char szLine[160];
  snprintf(szLine, sizeof(szLine), "GPU memory %s: %u resources, %.1f MB, %u heaps", szWhen, Stats.nAllocations,
           Stats.nAllocationBytes / 1048576.0, Stats.nHeaps);
  iLog->Log("XRenderD3D12: %s%s", szLine, Names.c_str());
  // The game's log drops the renderer's lines after its start: a file of our own, new each run, closed after each line
  // so that a run killed (DemoHost) keeps what it wrote.
  static bool s_bStarted = false;
  if (FILE *pFile = fopen("XRenderD3D12_memory.txt", s_bStarted ? "a" : "w"))
  {
    s_bStarted = true;
    fprintf(pFile, "%s%s\n", szLine, Names.c_str());
    fclose(pFile);
  }
}

int CD3D12Device::BeginOcclusion()
{
  int &n = m_nOcclusions[m_nFrameSlot];
  if (!m_bInFrame || !m_pOcclusion || n >= OCCLUSION_QUERIES)
    return -1;
  // The first draw with rays closes the list for it, which removes the device where a query is open.
  WaitAsyncCompute();
  m_pCmdList->BeginQuery(m_pOcclusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, m_nFrameSlot * OCCLUSION_QUERIES + n);
  return n++;
}

void CD3D12Device::EndOcclusion(int nQuery)
{
  if (m_bInFrame && m_pOcclusion && nQuery >= 0 && nQuery < m_nOcclusions[m_nFrameSlot])
    m_pCmdList->EndQuery(m_pOcclusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, m_nFrameSlot * OCCLUSION_QUERIES + nQuery);
}

void CD3D12Device::ReadOcclusionResults()
{
  const int n = m_nOcclusions[m_nFrameSlot];
  m_nOcclusions[m_nFrameSlot] = 0;
  m_OcclusionResults.clear();
  if (n <= 0)
    return;
  const size_t nFirst = (size_t)m_nFrameSlot * OCCLUSION_QUERIES;
  const D3D12_RANGE Range = { sizeof(uint64) * nFirst, sizeof(uint64) * (nFirst + n) };
  const uint64 *pCounts = nullptr;
  if (FAILED(m_pOcclusionReadback->Map(0, &Range, (void **)&pCounts)))
    return;
  m_OcclusionResults.assign(pCounts + nFirst, pCounts + nFirst + n);
  const D3D12_RANGE Written = {};
  m_pOcclusionReadback->Unmap(0, &Written);
}

void CD3D12Device::ClearColor(const float rgba[4])
{
  if (m_bInFrame && !m_bOffscreenShadowMap)
    ClearRenderTargetView(m_pOffscreen ? m_hOffscreenRTV : m_bInScene ? SceneRTV(0) : m_bInMsaa ? SceneRTV(8) : m_bInHdr ? SceneRTV(3) : GetBackBufferRTV(), rgba);
}

void CD3D12Device::ClearDepth(float fDepth, uint8 nStencil, bool bDepth, bool bStencil)
{
  // The scene's depth buffer has no stencil.
  const bool bScene = IsSceneBound();
  const auto Flags = (D3D12_CLEAR_FLAGS)((bDepth ? D3D12_CLEAR_FLAG_DEPTH : 0) | (bStencil && !bScene ? D3D12_CLEAR_FLAG_STENCIL : 0));
  if (m_bInFrame && Flags)
  {
    // Cleared through its writable view: DEPTH_WRITE whatever it is bound as.
    ID3D12Resource *pDepth = m_pOffscreen ? (m_bOffscreenShadowMap ? m_pOffscreen : nullptr) : bScene ? m_pSceneDepth.Get() : m_bInMsaa ? m_pMsaaDepth.Get()
                                                                                                                      : m_pDepth.Get();
    if (pDepth && m_Barriers.IsRegistered(pDepth))
      Require(pDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    FlushBarriersForDraw();
    m_pCmdList->ClearDepthStencilView(m_pOffscreen ? m_hOffscreenDSV : bScene ? SceneDSV() : m_bInMsaa ? MsaaDSV(false) : GetDSV(), Flags, fDepth,
                                      nStencil, 0, nullptr);  // barriers flushed
  }
  if (m_bInFrame && bScene && bDepth)
  {
    const float Depth[4] = { fDepth, 0, 0, 0 };
    ClearRenderTargetView(SceneRTV(2), Depth);
  }
}

bool CD3D12Device::CreateTargetCopies(CD3D12Resource &pColor, CD3D12Resource *pDepth)
{
  if (!m_pDevice)
    return false;
  D3D12_RESOURCE_DESC Desc = {};
  Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  Desc.Width = GetMainWidth();
  Desc.Height = GetMainHeight();
  Desc.DepthOrArraySize = 1;
  Desc.MipLevels = 1;
  Desc.Format = GetMainColorFormat();
  Desc.SampleDesc.Count = 1;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, ED3D12Memory::Committed,
                            L"XRenderD3D12 colour copy", pColor), "CreateResource (colour copy)"))
    return false;
  TrackState(pColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  if (!pDepth)
    return true;
  // The depth copy: the same format family and layout as the depth buffer, read through an SRV.
  Desc.Format = m_bInScene ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
  Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_DEFAULT, Desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, ED3D12Memory::Committed,
                            L"XRenderD3D12 depth copy", *pDepth), "CreateResource (depth copy)"))
  {
    ForgetState(pColor.Get());
    pColor.Reset();
    return false;
  }
  TrackState(pDepth->Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  return true;
}

bool CD3D12Device::CopyTargets(ID3D12Resource *pColor, ID3D12Resource *pDepth, const D3D12_BOX *pBox, bool bMsaaResolved)
{
  if (!m_bInFrame || !pColor)
    return false;
  // With MSAA its colour resolved (all of it: a resolve has no box), the depth from the depth buffer the caller
  // resolved.
  const bool bResolve = m_bInMsaa && !m_bInScene && !bMsaaResolved;
  ID3D12Resource *pMainColor = m_bInScene ? m_pSceneColor.Get() : bResolve ? m_pMsaaColor.Get() : m_bInHdr ? m_pHdrColor.Get() : GetBackBuffer();
  ID3D12Resource *pMainDepth = GetMainDepth();
  const auto Matches = [](ID3D12Resource *pCopy, ID3D12Resource *pSource, DXGI_FORMAT Format)
  {
    const D3D12_RESOURCE_DESC a = pCopy->GetDesc(), b = pSource->GetDesc();
    return a.Width == b.Width && a.Height == b.Height && a.Format == Format;
  };
  if (!Matches(pColor, pMainColor, GetMainColorFormat()) ||
      (pDepth && !Matches(pDepth, pMainDepth, m_bInScene ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS)))
    return false;
  // The main targets back in the states they had (drawn on, a depth also read), the copies read.
  const D3D12_RESOURCE_STATES SrcState = bResolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
  const D3D12_RESOURCE_STATES DstState = bResolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
  const D3D12_RESOURCE_STATES ColorHad = StateOr(pMainColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
  const D3D12_RESOURCE_STATES DepthHad = StateOr(pMainDepth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  RequireOr(pMainColor, ColorHad, SrcState);
  RequireOr(pColor, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, DstState);
  if (pDepth)
  {
    RequireOr(pMainDepth, DepthHad, D3D12_RESOURCE_STATE_COPY_SOURCE);
    RequireOr(pDepth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  }
  FlushBarriers();
  if (bResolve)
    m_pCmdList->ResolveSubresource(pColor, 0, pMainColor, 0, m_MsaaColorFormat);  // barriers flushed
  else if (pBox)
  {
    D3D12_TEXTURE_COPY_LOCATION Dst = {}, Src = {};
    Dst.pResource = pColor;
    Dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    Src.pResource = pMainColor;
    Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    m_pCmdList->CopyTextureRegion(&Dst, pBox->left, pBox->top, 0, &Src, pBox);  // barriers flushed
  }
  else
    m_pCmdList->CopyResource(pColor, pMainColor);  // barriers flushed
  if (pDepth)
    m_pCmdList->CopyResource(pDepth, pMainDepth);  // barriers flushed
  RequireOr(pMainColor, SrcState, ColorHad);
  RequireOr(pColor, DstState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  if (pDepth)
  {
    RequireOr(pMainDepth, D3D12_RESOURCE_STATE_COPY_SOURCE, DepthHad);
    RequireOr(pDepth, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }
  return true;
}

bool CD3D12Device::ReadBackBuffer(uint8 *pDst, int nWidth, int nHeight)
{
  if (!m_pDevice || !m_pSwapChain)
    return false;
  // With the highlight layer the frame target (between frames: the frame before's).
  if (m_pFrame)
    return ReadBackTexture(m_pFrame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, pDst, nWidth, nHeight);
  // The menu's gamma is the display's, not the picture's (the original's ramp is in no screenshot either).
  if (!m_bInFrame && m_bSdrFrame)
    return ReadBackTexture(m_pSdrFrame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, pDst, nWidth, nHeight);
  // Between frames the buffer drawn last (and presented) is the one before the current one.
  ID3D12Resource *pBack = m_bInFrame ? GetBackBuffer() : m_pBackBuffers[(m_pSwapChain->GetCurrentBackBufferIndex() + D3D12_BACKBUFFERS - 1) % D3D12_BACKBUFFERS].Get();
  return ReadBackTexture(pBack, m_bInFrame ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PRESENT, pDst, nWidth, nHeight);
}

bool CD3D12Device::ReadBackTexture(ID3D12Resource *pTexture, D3D12_RESOURCE_STATES State, uint8 *pDst, int nWidth, int nHeight)
{
  if (!m_pDevice || !pTexture || !pDst || nWidth <= 0 || nHeight <= 0)
    return false;
  const bool bInFrame = m_bInFrame;
  const D3D12_RESOURCE_DESC Desc = pTexture->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint;
  UINT64 nTotal = 0;
  m_pDevice->GetCopyableFootprints(&Desc, 0, 1, 0, &Footprint, nullptr, nullptr, &nTotal);

  const D3D12_RESOURCE_DESC BufDesc = D3D12BufferDesc(nTotal);
  CD3D12Resource pReadback;
  if (Failed(CreateResource(D3D12_HEAP_TYPE_READBACK, BufDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, ED3D12Memory::Committed,
                            L"XRenderD3D12 readback", pReadback), "CreateResource (readback)"))
    return false;

  if (!bInFrame)
  {
    WaitForGPU();
    OpenCmdList();
  }
  // A texture the tracker keeps from the state it is in, back to it after the copy (between frames the tracker is not
  // told: the barriers are raw).
  const bool bTracked = m_Barriers.IsRegistered(pTexture);
  if (bTracked)
    State = m_Barriers.GetState(pTexture);
  if (bTracked && bInFrame)
    Require(pTexture, D3D12_RESOURCE_STATE_COPY_SOURCE);
  else
    RawBarrier(pTexture, State, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION Src = {}, Dst = {};
  Src.pResource = pTexture;
  Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  Dst.pResource = pReadback.Get();
  Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  Dst.PlacedFootprint = Footprint;
  FlushBarriers();
  m_pCmdList->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);  // barriers flushed
  if (bTracked && bInFrame)
    Require(pTexture, State);
  else
    RawBarrier(pTexture, D3D12_RESOURCE_STATE_COPY_SOURCE, State);
  if (bInFrame)
    FlushFrame();
  else
  {
    m_pCmdList->Close();
    Execute(m_pQueue.Get(), m_pCmdList.Get());
    WaitForFence(Signal());
  }

  uint8 *pData = nullptr;
  const D3D12_RANGE Range = { 0, (SIZE_T)nTotal };
  if (FAILED(pReadback->Map(0, &Range, (void **)&pData)))
    return false;
  const int w = std::min(nWidth, (int)Desc.Width);
  const int h = std::min(nHeight, (int)Desc.Height);
  const size_t nPixel = Desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || Desc.Format == DXGI_FORMAT_R16G16B16A16_UNORM ? 8 : 4;
  memset(pDst, 0, (size_t)nWidth * nHeight * nPixel);
  for (int y = 0; y < h; y++)
    memcpy(pDst + (size_t)y * nWidth * nPixel, pData + Footprint.Offset + (size_t)y * Footprint.Footprint.RowPitch, (size_t)w * nPixel);
  const D3D12_RANGE None = { 0, 0 };
  pReadback->Unmap(0, &None);
  return true;
}

void CD3D12Device::LogDebugMessages()
{
  if (!m_pInfoQueue || !iLog)
    return;
  const UINT64 n = m_pInfoQueue->GetNumStoredMessages();
  std::vector<uint8> Buffer;
  for (UINT64 i = 0; i < n; i++)
  {
    SIZE_T nSize = 0;
    m_pInfoQueue->GetMessage(i, nullptr, &nSize);
    Buffer.resize(nSize);
    auto *pMsg = (D3D12_MESSAGE *)Buffer.data();
    if (FAILED(m_pInfoQueue->GetMessage(i, pMsg, &nSize)))
      continue;
    const bool bError = pMsg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
    if (bError)
      iLog->LogError("[D3D12] %s", pMsg->pDescription);
    else if (pMsg->Severity == D3D12_MESSAGE_SEVERITY_WARNING)
      iLog->LogWarning("[D3D12] %s", pMsg->pDescription);
    if (m_pDebugLog && (bError || pMsg->Severity == D3D12_MESSAGE_SEVERITY_WARNING))
      fprintf(m_pDebugLog.get(), "%s %s\n", bError ? "error" : "warning", pMsg->pDescription);
  }
  if (m_pDebugLog && n)
    fflush(m_pDebugLog.get());
  m_pInfoQueue->ClearStoredMessages();
}
