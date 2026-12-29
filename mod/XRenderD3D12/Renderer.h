// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: Renderer.h
//	Description: CD3D12Renderer, the IRenderer of the Direct3D 12 renderer.
//
//	The methods are declared by the file that implements them (the
//	vtable order is IRenderer's, whatever the order here):
//	  Renderer.cpp          - window, device, frame, camera, matrices, queries
//	  Renderer2D.cpp        - render states, 2D, lines, text, immediate drawing
//	  RendererTextures.cpp  - textures
//	  RendererShaders.cpp   - shaders and templates
//	  RendererBuffers.cpp   - vertex, index and leaf buffers
//	  Scene.cpp             - render objects, render elements, lights, EF_StartEf .. EF_EndEf3D
//	  Draw3D.cpp            - drawing the render items of EF_EndEf3D (no IRenderer methods)
//	  Upscale.cpp           - the upscaler of the main view (no IRenderer methods)
//	  AmbientOcclusion.cpp  - the ambient occlusion of the main view (no IRenderer methods)
//	  Stats.cpp             - r_Stats, the statistics of the frames on the screen (no IRenderer methods)
//	The state of a subsystem lives in its own class (m_pTextures, m_pShaders, m_pScene, ...).
//	All calls come from one thread.
//
//////////////////////////////////////////////////////////////////////

#pragma once

#include "D3D12Device.h"
#include "D3D12Pipeline.h"
#include "Upscaler.h"
#include "AmbientOcclusion.h"
#include "Shaders/Constants.h"
#include "WakeBodies.h"
#include "SpriteOrder.h"
#include "ShadowTint.h"
#include "DrawDistance.h"
#include "DrawExt.h"
#include "Wind.h"
#include "OceanSight.h"
#include <array>
#include <optional>

struct SRaySunConstants;
struct SGeomDraw;

struct SDisplayInfo;
enum class EDisplayOutput;

class CD3D12Device;
class CD3D12Upload;
class CD3D12Buffer;
class CD3D12Texture;
class CD3D12Descriptors;
class CD3D12Pipeline;
class CD3D12Compute;
class CD3D12Nrd;
class CD3D12RayScene;
class CTexture;
class CTextureManager;
class CShaderManager;
class CScene;
struct SRenderItem;
struct SFogVolume;
struct SScreenFxState;
struct SShaderProps;

//! GPU milliseconds per section added up over frames (CD3D12Device::GetGpuTimes), the sections in
//! the order they first came.
struct SGpuTimes
{
  std::vector<std::pair<const char *, double>> Sections;
  std::vector<std::pair<const char *, double>> Compute;   //!< the compute queue's beside them
  int nFrames = 0;

  //! The device's times of nTimedFrames frames.
  void Add(const CD3D12Device &Device, int nTimedFrames);
  void Reset()
  {
    Sections.clear();
    Compute.clear();
    nFrames = 0;
  }
};

//! r_Stats: the numbers of the frames added up (Stats.cpp), and the memory when they were.
struct SFrameStats
{
  SGpuTimes Gpu;
  int nFrames = 0;
  double fFrameMs = 0;            //!< the time between frames
  double fMinFrameMs = 0;         //!< the shortest and the longest of them
  double fMaxFrameMs = 0;
  double fWaitMs = 0;             //!< waiting for the GPU at the start of the frame (CD3D12Device::BeginFrame)
  double fPresentMs = 0;          //!< Present
  double fDraws = 0;              //!< DrawGeometry's draws
  double fPSOChanges = 0;         //!< of them, those with another pipeline state than the draw before
  double fDrawExt = 0;            //!< of them, those that uploaded the rest of their constants (b3; DrawExt.h)
  double fDrawBytes = 0;          //!< the bytes of the draws' constants (b1 and b3)
  double fTriangles = 0;
  double fBarrierCalls = 0;       //!< the frame's ResourceBarrier calls (CD3D12Device::GetBarrierStats), those after work, the barriers
  double fBarrierDrains = 0;
  double fBarriers = 0;
  double fFrameMemory = 0;        //!< bytes of per frame memory (CD3D12Upload::AllocFrame)
  double fMade = 0;               //!< resources made and freed, with their bytes (CD3D12Device::TakeMemoryChurn)
  double fMadeBytes = 0;
  double fFreed = 0;
  double fFreedBytes = 0;
  uint32 nMaxMade = 0;            //!< made in the frame that made the most
  SD3D12MemoryStats Memory;       //!< the allocator's (CD3D12Device::GetMemoryStats)
  uint64 nResourceBytes = 0;      //!< the textures and buffers (CD3D12Upload::GetResourceBytes)
  uint64 nRayBytes = 0;           //!< the acceleration structures of the static geometry
  int nTextures = 0;              //!< the textures with a GPU picture, and of them those upscaled (r_TexUpscaled), with their bytes
  int nUpscaled = 0;
  uint64 nTextureBytes = 0;
  uint64 nUpscaledBytes = 0;
  size_t nPSOs = 0;               //!< the pipeline states made
};

class CD3D12Renderer : public IRenderer
{
public:
  CD3D12Renderer();
  ~CD3D12Renderer();

  //! The console variables (PackageRenderConstructor, before SetType and Init).
  void RegisterVariables();
  //! The variables of the original renderer this one does not read (ConsoleVariables.cpp).
  void RegisterOtherVariables();
  //! r_VolumetricFog (one of them): the fog volume passes are drawn.
  bool IsVolumetricFogOn();
  //! r_ScopeLens_fx (one of them): the glass of the scopes is drawn.
  bool IsScopeLensOn();
  //! r_NoDrawNear (one of them) not 0: the first person weapon and arms (FOB_NEAREST, eS_Nearest) are not drawn, as the
  //! original leaves them out (a fly-through's camera is not the player's: they hang where his eyes are).
  bool IsNoDrawNear();
  //! r_Parallax's depth for a surface of this diffuse texture: r_ParallaxDepth times, with r_ParallaxMaterials, its share
  //! by its physical material (CTexture::m_fParallaxShare); 0 with r_Parallax 0 (Draw3D.cpp).
  float ParallaxDepthOf(const CTexture &Diffuse) const;
  //! The mean roughness of a diffuse texture's RayMaster maps (its roughness map's, else its material map's red; 1 without).
  static float PbrMeanRoughness(const CTexture &Diffuse);
  //! The means within which a texture's lit draws reflect by rays (d3d12_RTPbrReflections): a metal (the material map's
  //! green, PBR_REFLECT_METAL or more) not rough (its mean roughness PBR_REFLECT_METAL_ROUGH or less: a metal's rays fade
  //! out from 0.45 to 0.65, PbrSpecular.hlsli's PbrReflectWeight), else a glossy one (PBR_REFLECT_ROUGH or less: a
  //! dielectric's from 0.2 to 0.35).
  static constexpr float PBR_REFLECT_METAL = 0.25f;
  static constexpr float PBR_REFLECT_METAL_ROUGH = 0.6f;
  static constexpr float PBR_REFLECT_ROUGH = 0.3f;
  //! d3d12_RTPbrReflections with surfaces' rays on (WantsRaySurfaces): whether the specular draws of a diffuse texture
  //! reflect the scene by rays: its material map loaded and its means a metal's or a smooth one's (Draw3D.cpp).
  bool PbrReflects(const CTexture &Diffuse) const;
  //! r_HDRRendering (one of them) not 0: the main view is drawn through the HDR pipeline (Hdr.cpp).
  bool IsHdrOn() const;

  //////////////////////////////////////////////////////////////////////////
  // Renderer.cpp

  virtual WIN_HWND Init(int x,int y,int width,int height,unsigned int cbpp, int zbpp, int sbits, bool fullscreen,WIN_HINSTANCE hinst, WIN_HWND Glhwnd=0, WIN_HDC Glhdc=0, WIN_HGLRC hGLrc=0, bool bReInit=false) override;
  virtual bool SetCurrentContext(WIN_HWND hWnd) override;
  virtual bool CreateContext(WIN_HWND hWnd, bool bAllowFSAA=false) override;
  virtual bool DeleteContext(WIN_HWND hWnd) override;
  virtual int GetFeatures() override;
  virtual int GetMaxTextureMemory() override;
  virtual void ShutDown(bool bReInit=false) override;
  virtual int EnumDisplayFormats(TArray<SDispFormat>& Formats, bool bReset) override;
  virtual bool ChangeResolution(int nNewWidth, int nNewHeight, int nNewColDepth, int nNewRefreshHZ, bool bFullScreen) override;
  virtual void Release() override;
  virtual void FreeResources(int nFlags) override;
  virtual void RefreshResources(int nFlags) override;
  virtual void PreLoad (void) override;
  virtual void PostLoad (void) override;
  virtual void BeginFrame (void) override;
  virtual void Update (void) override;
  virtual void ShareResources( IRenderer *renderer ) override;
  virtual void GetViewport(int *x, int *y, int *width, int *height) override;
  virtual void SetViewport(int x=0, int y=0, int width=0, int height=0) override;
  virtual void SetScissor(int x=0, int y=0, int width=0, int height=0) override;
  virtual void MakeCurrent() override;
  virtual void CheckError(const char *comment) override;
  virtual void SetCamera(const CCamera &cam) override;
  virtual const CCamera& GetCamera() override;
  virtual bool SetGammaDelta(const float fGamma) override;
  virtual bool ChangeDisplay(unsigned int width,unsigned int height,unsigned int cbpp) override;
  virtual void ChangeViewport(unsigned int x,unsigned int y,unsigned int width,unsigned int height) override;
  virtual int SetPolygonMode(int mode) override;
  virtual int GetWidth() override;
  virtual int GetHeight() override;
  virtual void GetMemoryUsage(ICrySizer* Sizer) override;
  virtual void ScreenShot(const char *filename=NULL) override;
  virtual int GetColorBpp() override;
  virtual int GetDepthBpp() override;
  virtual int GetStencilBpp() override;
  virtual void ProjectToScreen( float ptx, float pty, float ptz, float *sx, float *sy, float *sz ) override;
  virtual int UnProject(float sx, float sy, float sz, float *px, float *py, float *pz, const float modelMatrix[16], const float projMatrix[16], const int viewport[4]) override;
  virtual int UnProjectFromScreen( float sx, float sy, float sz, float *px, float *py, float *pz) override;
  virtual void GetModelViewMatrix(float *mat) override;
  virtual void GetModelViewMatrix(double *mat) override;
  virtual void GetProjectionMatrix(double *mat) override;
  virtual void GetProjectionMatrix(float *mat) override;
  virtual Vec3 GetUnProject(const Vec3 &WindowCoords,const CCamera &cam) override;
  virtual void RenderToViewport(const CCamera &cam, float x, float y, float width, float height) override;
  virtual void *EF_Query(int Query, int Param=0) override;
  virtual int GetPolyCount() override;
  virtual void GetPolyCount(int &nPolygons,int &nShadowVolPolys) override;
  virtual void SetClearColor(const Vec3 & vColor) override;
  virtual int GetFrameID(bool bIncludeRecursiveCalls=true) override;
  virtual void MakeMatrix(const Vec3 & pos, const Vec3 & angles,const Vec3 & scale, Matrix44* mat) override;
  virtual void EnableVSync(bool enable) override;
  virtual void PushMatrix() override;
  virtual void RotateMatrix(float a,float x,float y,float z) override;
  virtual void RotateMatrix(const Vec3 & angels) override;
  virtual void TranslateMatrix(float x,float y,float z) override;
  virtual void ScaleMatrix(float x,float y,float z) override;
  virtual void TranslateMatrix(const Vec3 &pos) override;
  virtual void MultMatrix(float * mat) override;
  virtual void LoadMatrix(const Matrix44 *src=0) override;
  virtual void PopMatrix() override;
  virtual void ResetToDefault() override;
  virtual void ClearDepthBuffer() override;
  virtual void ClearColorBuffer(const Vec3 vColor) override;
  virtual void ReadFrameBuffer(unsigned char * pRGB, int nSizeX, int nSizeY, bool bBackBuffer, bool bRGBA, int nScaledX=-1, int nScaledY=-1) override;
  virtual char GetType() override;
  virtual char* GetVertexProfile(bool bSupportedProfile) override;
  virtual char* GetPixelProfile(bool bSupportedProfile) override;
  virtual void SetType(char type) override;
  virtual unsigned int MakeSprite(float object_scale, int tex_size, float angle, IStatObj * pStatObj, uchar * pTmpBuffer, uint def_tid) override;
  virtual unsigned int Make3DSprite(int nTexSize, float fAngleStep, IStatObj * pStatObj) override;
  virtual ShadowMapFrustum * MakeShadowMapFrustum(ShadowMapFrustum * lof, ShadowMapLightSource * pLs, const Vec3 & obj_pos, list2<IStatObj*> * pStatObjects, int shadow_type) override;
  virtual void DrawObjSprites(list2<CStatObjInst*> *pList, float fMaxViewDist, CObjManager *pObjMan) override;
  virtual void EnableSwapBuffers(bool bEnable) override;
  virtual WIN_HWND GetHWND() override;
  virtual void OnEntityDeleted(IEntityRender * pEntityRender) override;
  virtual int EnumAAFormats(TArray<SAAFormat>& Formats, bool bReset) override;
  virtual int CreateRenderTarget (int nWidth, int nHeight, ETEX_Format eTF) override;
  virtual bool DestroyRenderTarget (int nHandle) override;
  virtual bool SetRenderTarget (int nHandle) override;
  virtual float EF_GetWaterZElevation(float fX, float fY) override;
  virtual void EF_PolygonOffset(bool bEnable, float fFactor, float fUnits) override;

  //////////////////////////////////////////////////////////////////////////
  // Renderer2D.cpp

  virtual void DrawTriStrip(CVertexBuffer *src, int vert_num=4) override;
  virtual void *GetDynVBPtr(int nVerts, int &nOffs, int Pool) override;
  virtual void DrawDynVB(int nOffs, int Pool, int nVerts) override;
  virtual void DrawDynVB(struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F *pBuf, ushort *pInds, int nVerts, int nInds, int nPrimType) override;
  virtual void Draw3dBBox(const Vec3 &mins,const Vec3 &maxs, int nPrimType=DPRIM_WHIRE_BOX) override;
  virtual void Draw3dPrim(const Vec3 &mins,const Vec3 &maxs, int nPrimType=DPRIM_WHIRE_BOX, const float* fRGBA = NULL) override;
  virtual void SetTexture(int tnum, ETexType Type=eTT_Base) override;
  virtual void SetWhiteTexture() override;
  virtual void WriteXY(CXFont *currfont,int x,int y, float xscale,float yscale,float r,float g,float b,float a,const char *message, ...) override;
  virtual void Draw2dText( float posX,float posY,const char *szText,SDrawTextInfo &info ) override;
  virtual void Draw2dImage (float xpos,float ypos,float w,float h,int texture_id,float s0=0,float t0=0,float s1=1,float t1=1,float angle=0,float r=1,float g=1,float b=1,float a=1,float z=1) override;
  virtual void DrawImage(float xpos,float ypos,float w,float h,int texture_id,float s0,float t0,float s1,float t1,float r,float g,float b,float a) override;
  virtual bool FontUploadTexture(class CFBitmap*, ETEX_Format eTF=eTF_8888) override;
  virtual void FontReleaseTexture(class CFBitmap *pBmp) override;
  virtual void FontSetTexture(class CFBitmap*, int nFilterMode) override;
  virtual void FontSetTexture(int nTexId, int nFilterMode) override;
  virtual void FontSetRenderingState(unsigned long nVirtualScreenWidth, unsigned long nVirtualScreenHeight) override;
  virtual void FontSetBlending(int src, int dst) override;
  virtual void FontRestoreRenderingState() override;
  virtual void EF_AddPolyToScene2D(int Ef, int numPts, SColorVert2D *verts) override;
  virtual void EF_AddPolyToScene2D(SShaderItem si, int nTempl, int numPts, SColorVert2D *verts) override;
  virtual void EF_EndEf2D(bool bSort) override;
  virtual bool EF_DrawEfForName(char *name, float x, float y, float width, float height, CFColor& col, int nTempl=-1) override;
  virtual bool EF_DrawEfForNum(int num, float x, float y, float width, float height, CFColor& col, int nTempl=-1) override;
  virtual bool EF_DrawEf(IShader *ef, float x, float y, float width, float height, CFColor& col, int nTempl=-1) override;
  virtual bool EF_DrawEf(SShaderItem si, float x, float y, float width, float height, CFColor& col, int nTempl=-1) override;
  virtual bool EF_DrawPartialEfForName(char *name, SVrect *vr, SVrect *pr, CFColor& col) override;
  virtual bool EF_DrawPartialEfForNum(int num, SVrect *vr, SVrect *pr, CFColor& col) override;
  virtual bool EF_DrawPartialEf(IShader *ef, SVrect *vr, SVrect *pr, CFColor& col, float iwdt=0, float ihgt=0) override;
  virtual void DrawLabelImage(const Vec3 &vPos,float fSize,int nTextureId) override;
  virtual void DrawLabel(Vec3 pos, float font_size, const char * label_text, ...) override;
  virtual void DrawLabelEx(Vec3 pos, float font_size, float * pfColor, bool bFixedSize, bool bCenter, const char * label_text, ...) override;
  virtual void Draw2dLabel( float x,float y, float font_size, float * pfColor, bool bCenter, const char * label_text, ...) override;
  virtual float ScaleCoordX(float value) override;
  virtual float ScaleCoordY(float value) override;
  virtual void SetState(int State) override;
  virtual void SetCullMode (int mode=R_CULL_BACK) override;
  virtual bool EnableFog (bool enable) override;
  virtual void SetFog (float density,float fogstart,float fogend,const float *color,int fogmode) override;
  virtual void EnableTexGen(bool enable) override;
  virtual void SetTexgen (float scaleX,float scaleY,float translateX=0,float translateY=0) override;
  virtual void SetTexgen3D(float x1, float y1, float z1, float x2, float y2, float z2) override;
  virtual void SetLodBias (float value=R_DEFAULT_LODBIAS) override;
  virtual void SetColorOp(byte eCo, byte eAo, byte eCa, byte eAa) override;
  virtual void EnableTMU(bool enable) override;
  virtual void SelectTMU(int tnum) override;
  virtual void TextToScreen(float x, float y, const char * format, ...) override;
  virtual void TextToScreenColor(int x, int y, float r, float g, float b, float a, const char * format, ...) override;
  virtual void SetMaterialColor(float r, float g, float b, float a) override;
  virtual void Draw2dLine (float x1,float y1,float x2,float y2) override;
  virtual void SetLineWidth(float fWidth) override;
  virtual void DrawLine(const Vec3 & vPos1, const Vec3 & vPos2) override;
  virtual void DrawLineColor(const Vec3 & vPos1, const CFColor & vColor1, const Vec3 & vPos2, const CFColor & vColor2) override;
  virtual void Graph(byte *g, int x, int y, int wdt, int hgt, int nC, int type, char *text, CFColor& color, float fScale) override;
  virtual void DrawBall(float x, float y, float z, float radius) override;
  virtual void DrawBall(const Vec3 & pos, float radius ) override;
  virtual void DrawPoint(float x, float y, float z, float fSize = 0.0f) override;
  virtual void FlushTextMessages() override;
  virtual void DrawQuad(const Vec3 &right, const Vec3 &up, const Vec3 &origin,int nFlipMode=0) override;
  virtual void DrawQuad(float dy,float dx, float dz, float x, float y, float z) override;
  virtual void SetFogColor(float * color) override;
  virtual void TransformTextureMatrix(float x, float y, float angle, float scale) override;
  virtual void ResetTextureMatrix() override;
  virtual void Set2DMode(bool enable, int ortox, int ortoy) override;
  virtual void SetTexClampMode(bool clamp) override;

  //////////////////////////////////////////////////////////////////////////
  // RendererTextures.cpp

  virtual bool SaveTga(unsigned char *sourcedata,int sourceformat,int w,int h,const char *filename,bool flip) override;
  virtual void WriteDDS(byte *dat, int wdt, int hgt, int Size, const char *name, EImFormat eF, int NumMips) override;
  virtual void WriteTGA(byte *dat, int wdt, int hgt, const char *name, int bits) override;
  virtual void WriteJPG(byte *dat, int wdt, int hgt, char *name) override;
  virtual int FontCreateTexture(int Width, int Height, byte *pData, ETEX_Format eTF=eTF_8888) override;
  virtual bool FontUpdateTexture(int nTexId, int X, int Y, int USize, int VSize, byte *pData) override;
  virtual bool EF_PrecacheResource(ITexPic *pTP, float fDist, float fTimeToReady, int Flags) override;
  virtual void EF_ReloadTextures () override;
  virtual ITexPic *EF_GetTextureByID(int Id) override;
  virtual ITexPic *EF_LoadTexture(const char* nameTex, uint flags, uint flags2, byte eTT, float fAmount1=-1.0f, float fAmount2=-1.0f, int Id=-1, int BindId=0) override;
  virtual int EF_LoadLightmap (const char *name) override;
  virtual bool EF_ScanEnvironmentCM (const char *name, int size, Vec3& Pos) override;
  virtual bool EF_SetLightHole(Vec3 vPos, Vec3 vNormal, int idTex, float fScale=1.0f, bool bAdditive=true) override;
  virtual unsigned int DownLoadToVideoMemory(unsigned char *data,int w, int h, ETEX_Format eTFSrc, ETEX_Format eTFDst, int nummipmap, bool repeat=true, int filter=FILTER_BILINEAR, int Id=0, char *szCacheName=NULL, int flags=0) override;
  virtual void UpdateTextureInVideoMemory(uint tnum, unsigned char *newdata,int posx,int posy,int w,int h,ETEX_Format eTFSrc=eTF_0888) override;
  virtual unsigned int LoadTexture(const char * filename,int *tex_type=NULL,unsigned int def_tid=0,bool compresstodisk=true,bool bWarn=true) override;
  virtual bool DXTCompress( byte *raw_data,int nWidth,int nHeight,ETEX_Format eTF, bool bUseHW, bool bGenMips, int nSrcBytesPerPix, MIPDXTcallback callback=0) override;
  virtual bool DXTDecompress(byte *srcData,byte *dstData, int nWidth,int nHeight,ETEX_Format eSrcTF, bool bUseHW, int nDstBytesPerPix) override;
  virtual void RemoveTexture(unsigned int TextureId) override;
  virtual void RemoveTexture(ITexPic * pTexPic) override;
  virtual int GenerateAlphaGlowTexture(float k) override;
  virtual int LoadAnimatedTexture(const char * format,const int nCount) override;
  virtual void RemoveAnimatedTexture(AnimTexInfo * pInfo) override;
  virtual AnimTexInfo * GetAnimTexInfoFromId(int nId) override;
  virtual int ScreenToTexture() override;

  //////////////////////////////////////////////////////////////////////////
  // RendererShaders.cpp

  virtual bool EF_PrecacheResource(IShader *pSH, float fDist, float fTimeToReady, int Flags) override;
  virtual IShader *EF_LoadShader (const char *name, EShClass Class, int flags=0, uint64 nMaskGen=0) override;
  virtual SShaderItem EF_LoadShaderItem (const char *name, EShClass Class, bool bShare, const char *templName, int flags=0, SInputShaderResources *Res=NULL, uint64 nMaskGen=0) override;
  virtual bool EF_ReloadFile (const char *szFileName) override;
  virtual void EF_ReloadShaderFiles (int nCategory) override;
  virtual IShader *EF_CopyShader(IShader *ef) override;
  virtual int EF_ReadAllImgFiles(IShader *ef, SShaderTexUnit *tl, STexAnim *ta, char *name) override;
  virtual char **EF_GetShadersForFile(const char *File, int num) override;
  virtual SLightMaterial *EF_GetLightMaterial(char *Str) override;
  virtual bool EF_RegisterTemplate(int nTemplId, char *Name, bool bReplace) override;
  virtual bool EF_HideTemplate(const char *name) override;
  virtual bool EF_UnhideTemplate(const char *name) override;
  virtual bool EF_UnhideAllTemplates() override;
  virtual void EF_ConstructEf(IShader *Ef) override;
  virtual void SetGlobalShaderTemplateId(int nTemplateId) override;
  virtual int GetGlobalShaderTemplateId() override;

  //////////////////////////////////////////////////////////////////////////
  // RendererBuffers.cpp

  virtual void SetFenceCompleted(CVertexBuffer * buffer) override;
  virtual CVertexBuffer *CreateBuffer(int vertexcount,int vertexformat, const char *szSource, bool bDynamic=false) override;
  virtual void ReleaseBuffer(CVertexBuffer *bufptr) override;
  virtual void DrawBuffer(CVertexBuffer *src,SVertexStream *indicies,int numindices, int offsindex, int prmode,int vert_start=0,int vert_stop=0, CMatInfo *mi=NULL) override;
  virtual void UpdateBuffer(CVertexBuffer *dest,const void *src,int vertexcount, bool bUnLock, int nOffs=0, int Type=0) override;
  virtual void CreateIndexBuffer(SVertexStream *dest,const void *src,int indexcount) override;
  virtual void UpdateIndexBuffer(SVertexStream *dest,const void *src, int indexcount, bool bUnLock=true) override;
  virtual void ReleaseIndexBuffer(SVertexStream *dest) override;
  virtual bool EF_PrecacheResource(CLeafBuffer *pPB, float fDist, float fTimeToReady, int Flags) override;
  virtual CLeafBuffer * CreateLeafBuffer(bool bDynamic, const char *szSource="Unknown", class CIndexedMesh * pIndexedMesh=0) override;
  virtual CLeafBuffer * CreateLeafBufferInitialized( void * pVertBuffer, int nVertCount, int nVertFormat, ushort* pIndices, int nIndices, int nPrimetiveType, const char *szSource, EBufferType eBufType = eBT_Dynamic, int nMatInfoCount=1, int nClientTextureBindID=0, bool (*PrepareBufferCallback)(CLeafBuffer *, bool)=NULL, void *CustomData=NULL, bool bOnlyVideoBuffer=false, bool bPrecache=true) override;
  virtual void DeleteLeafBuffer(CLeafBuffer * pLBuffer) override;

  //////////////////////////////////////////////////////////////////////////
  // Scene.cpp

  virtual bool EF_PrecacheResource(CDLight *pLS, float fDist, float fTimeToReady, int Flags) override;
  virtual void EF_EnableHeatVision(bool bEnable) override;
  virtual bool EF_GetHeatVision() override;
  virtual void EF_AddPolyToScene3D(int Ef, int numPts, SColorVert *verts, CCObject *obj=NULL, int nFogID=0) override;
  virtual CCObject *EF_AddSpriteToScene(int Ef, int numPts, SColorVert *verts, CCObject *obj, byte *inds=NULL, int ninds=0, int nFogID=0) override;
  virtual void EF_AddSplash (Vec3 Pos, eSplashType eST, float fForce, int Id=-1) override;
  virtual CRendElement *EF_CreateRE (EDataType edt) override;
  virtual void EF_StartEf () override;
  virtual CCObject *EF_GetObject (bool bTemp=false, int num=-1) override;
  virtual void EF_AddEf (int NumFog, CRendElement *re, IShader *ef, SRenderShaderResources *sr, CCObject *obj, int nTempl, IShader *efState=0, int nSort=0) override;
  virtual void EF_EndEf3D (int nFlags) override;
  virtual bool EF_IsFakeDLight (CDLight *Source) override;
  virtual void EF_ADDDlight(CDLight *Source) override;
  virtual void EF_ClearLightsList() override;
  virtual bool EF_UpdateDLight(CDLight *pDL) override;
  virtual void EF_SetWorldColor(float r, float g, float b, float a=1.0f) override;
  virtual int EF_RegisterFogVolume(float fMaxFogDist, float fFogLayerZ, CFColor color, int nIndex=-1, bool bCaustics=false) override;

  //////////////////////////////////////////////////////////////////////////
  // Renderer.cpp, helpers

  //! Opens the device's frame if the engine draws outside BeginFrame / Update; false without a device.
  bool EnsureFrame();
  //! The engine's r_Width / r_Height / r_Fullscreen changed: new window, display mode and back
  //! buffer size (checked in Update).
  void CheckResolutionChange();
  //! The frame's size and the device's; what the device cannot have (the console's r_Width) leaves both as they were.
  bool ResizeFrame(int nWidth, int nHeight);
  //! The graphics device is gone for good (a hang, a driver's update): the desktop's mode back, a message, and the game quits.
  void QuitWithoutDevice();
  //! Our window windowed (outer size nWidth x nHeight, where it was before full screen) or full
  //! screen (ShowFullScreen).
  void SetWindowMode(bool bFullScreen, int nWidth, int nHeight);
  //! Full screen: the display mode nWidth x nHeight (SetDisplayMode), and the window over the monitor.
  void ShowFullScreen(int nWidth, int nHeight);
  //! The window's display to the mode nWidth x nHeight (32 bits, the highest refresh rate of that
  //! size) as the original's full screen does; the desktop's own mode when it is that size. False
  //! when the display has no such mode: it keeps its own and the back buffer is stretched over it.
  bool SetDisplayMode(int nWidth, int nHeight);
  //! The display's mode back to the desktop's, if SetDisplayMode changed it.
  void RestoreDisplayMode();
  //! WM_ACTIVATEAPP: full screen, losing the focus (Alt+Tab) minimises the window with the
  //! desktop's mode back; getting it again shows it full screen.
  void OnActivateApp(bool bActive);
  //! Our window procedure in front of FarCry.exe's (m_pfnGameWndProc): WM_ACTIVATEAPP.
  static LRESULT CALLBACK WindowProc(HWND hWnd, UINT nMsg, WPARAM wParam, LPARAM lParam);
  //! d3d12_GpuTimes: from here on the GPU time counts for szSection (static storage), in the main
  //! view only (a nested scene counts for the section that renders it).
  void GpuSection(const char *szSection);
  //! d3d12_GpuTimes: after each frame; every so many frames the averages to the log.
  void ReportGpuTimes();

  //////////////////////////////////////////////////////////////////////////
  // Stats.cpp: r_Stats, the statistics of the frames on the screen

  //! After each frame (Update): the device's GPU times since the last call to d3d12_GpuTimes'
  //! report and to r_Stats, the frame's numbers to m_StatsSum, every half second to m_Stats.
  void CollectStats();
  //! d3d12_FrameLog: a line per frame to XRenderD3D12_frames.txt (from CollectStats, before the
  //! GPU times are taken).
  void LogFrame();
  //! The CPU's clock in milliseconds (QueryPerformanceCounter).
  static double CpuMs();
  //! Adds the CPU time of its scope to a counter (d3d12_FrameLog).
  struct SCpuTime
  {
    double &fMs;
    const double fStart = CpuMs();
    explicit SCpuTime(double &fCounter) : fMs(fCounter) {}
    ~SCpuTime() { fMs += CpuMs() - fStart; }
  };
  //! The statistics over the frame, once a frame: at Update, or when the frame is read before it
  //! (ReadFrameBuffer: a demo's frames); with r_DisplayInfo also the view's at the top right.
  void DrawStats();
  //! r_DisplayInfo: its value from now on is the console's to the renderer (m_DisplayInfo), the
  //! variable itself stays 0, so that the engine does not draw its own block.
  void TakeDisplayInfo();
  //! The projection of the main view from the camera.
  static Matrix44 MakeProjection(const CCamera &cam);

  //////////////////////////////////////////////////////////////////////////
  // Draw.cpp: every draw goes through here

  //! b0 of the following draws is made again from the camera, sun, fog and screen (after SetCamera,
  //! a new sun, ...).
  void InvalidateFrameConstants() { m_nFrameCB = 0; }
  //! The frame constants of the current camera and settings; bScene: for the draws into an
  //! upscaler's scene (its size, jitter and mip bias).
  void MakeFrameConstants(SFrameConstants &fc, bool bScene) const;
  //! One draw: the pipeline state of Key, dc as b1, VB in slot 0 with the default stream in slot 1
  //! and pTexCoord1 in slot 2, pTangents in slot 3, pPrevPos in slot 4 (where the motion is written), the index buffer when pIB; nCount indices (or
  //! vertices) from nFirst. Viewport m_Viewport with the depth range m_fDepthMin..m_fDepthMax;
  //! scissor from SetScissor or m_bItemScissor (in an upscaler's scene both scaled to its size,
  //! and the key's target 0 made 3).
  void DrawGeometry(const SPipelineKey &Key, const SDrawConstants &dc, D3D_PRIMITIVE_TOPOLOGY eTopology, const D3D12_VERTEX_BUFFER_VIEW &VB,
    const D3D12_INDEX_BUFFER_VIEW *pIB, uint32 nCount, uint32 nFirst = 0, int nBaseVertex = 0, const D3D12_VERTEX_BUFFER_VIEW *pTexCoord1 = nullptr,
    const D3D12_VERTEX_BUFFER_VIEW *pTangents = nullptr, uint32 nInstances = 1, const D3D12_VERTEX_BUFFER_VIEW *pPrevPos = nullptr);
  //! The same with the vertices (and indices) copied into per frame memory. Fans are not supported
  //! by Direct3D 12: the callers make lists.
  void DrawImmediate(const SPipelineKey &Key, const SDrawConstants &dc, D3D_PRIMITIVE_TOPOLOGY eTopology, int nVertexFormat,
    const void *pVerts, int nVerts, const ushort *pInds = nullptr, int nInds = 0);
  //! Constants with identity matrices, white colour and nothing switched on.
  static SDrawConstants DefaultDrawConstants();
  //! An orthographic projection of a w x h pixel screen with the origin at the top left (row vectors).
  static Matrix44 MakeOrtho(float w, float h);

  float m_fDepthMin = 0, m_fDepthMax = 1;   //!< viewport depth range of the next draws
  bool m_bItemScissor = false;              //!< the scissor rectangle of the object being drawn
  bool m_bNoDepthWrite = false;             //!< the draws write no depth (DrawItems: the bodies the water looks past, d3d12_UnderwaterBodies)
  RECT m_ItemScissor = {};
  bool m_bTargetRect = false;               //!< drawing off screen: the viewport is m_TargetRect, not the whole target
  RECT m_TargetRect = {};
  D3D12_GPU_VIRTUAL_ADDRESS m_nFrameCB = 0; //!< b0, 0 when it has to be made again
  bool m_bFrameCBScene = false;             //!< m_nFrameCB was made for an upscaler's scene
  bool m_bFrameCBHdr = false;               //!< m_nFrameCB was made for a target of D3D12_HDR_FORMAT
  float m_SunDir[3] = { 0, 0, 1 };          //!< towards the sun, world space (frame constants)
  float m_SunColor[3] = { 1, 1, 1 };
  float m_SunSpec[3] = { 0, 0, 0 };          //!< the sun's specular colour

  //////////////////////////////////////////////////////////////////////////
  // Renderer2D.cpp helpers

  //! Key and constants from the render state of SetState, SetCullMode, SetTexture, SetColorOp,
  //! the texture matrix and the polygon mode. bVertexColor: the vertices have colours.
  void ApplyRenderState(SPipelineKey &Key, SDrawConstants &dc, int nVertexFormat, bool bVertexColor);
  //! The transform of immediate draws: the 2D mode's orthographic projection, else the camera.
  Matrix44 GetImmediateViewProj() const;
  //! mWorldViewProj of an immediate draw (GetImmediateViewProj), and its motion vectors (static in
  //! the world, none in the 2D mode).
  void SetImmediateTransform(SDrawConstants &dc) const;

  //! Draw3dBBox: drawn by Update just before Present, with the camera and viewport of that moment.
  void DrawQueuedBoxes();
  //! A box (or line) of Draw3dBBox / Draw3dPrim. pRGBA NULL: the material colour.
  void DrawBox(const Vec3 &vMin, const Vec3 &vMax, int nPrimType, const float *pRGBA);
  //! Text in the 800 x 600 virtual screen with the engine's default font.
  void DrawText800(float x, float y, float fSize, const float *pRGBA, bool bCenter, const char *szText);

  struct SQueuedBox
  {
    Vec3 vMin, vMax;
    int nPrimType;
  };
  std::vector<SQueuedBox> m_QueuedBoxes;
  bool m_bFontState = false;                //!< between FontSetRenderingState and FontRestoreRenderingState
  int m_nFontTexture = -1;
  float m_fFontScreenW = 0, m_fFontScreenH = 0;
  std::vector<struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F> m_DynVB; //!< GetDynVBPtr

  //////////////////////////////////////////////////////////////////////////
  // Draw3D.cpp

  //! Draws the sorted render items of one list of EF_EndEf3D.
  void DrawItems(SRenderItem *pItems, int nItems, int eList);
  //! Before the opaque list (EF_EndEf3D, before what it makes for the list: the ambient light's target,
  //! the scene for rays): the sun, the first person projection, the clear of the main view and, with an
  //! upscaler or the path tracer, its scene targets bound (BeginMainScene).
  void BeginScene3D();
  void DrawLeafItem(const SRenderItem &it);
  //! r_VegetationBending: the wind on an object in the pass being drawn, false with none.
  bool GetPlantWind(const CCObject *pObj, Wind::SWind &w);
  //! Heat vision: how hot an item is, 0 to 1 (FOB_HOTAMBIENT, a heat source among its lights).
  float ItemHeat(const SRenderItem &it) const;
  //! The lights of an object besides the sun as the draw's own lights (SDrawConstants::vLightPos).
  void SetObjectLights(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB);
  //! d3d12_LightmapSpecular: the lamps baked into the object's light map after the draw's lights, for their highlights
  //! alone (XR_LIGHT_LIGHTMAP_LAMP); false with none.
  bool AddLightmapLamps(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB);
  //! The path tracer's G-buffer draw of a lit object: its fill lights (DLF_AMBIENT_LIGHT, directional) as its lights,
  //! none with d3d12_PTFillLights (General.hlsl XR_PT adds them to its ambient light).
  void SetPathFillLights(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, CLeafBuffer *pLB);
  //! The detail texture of the terrain sectors (TerrainWithDefaultDetailTexture: always
  //! textures/terrain/detail/default, whatever r_DetailDefault and r_DetailTextures say); NULL
  //! without one.
  CTexture *GetDetailTexture();
  //! The normal map of a material (EFTT_NORMALMAP, else EFTT_BUMP; loaded on first use); NULL
  //! without one or when its file is missing.
  CTexture *GetNormalMap(SRenderShaderResources *pRes);
  //! The gloss map (EFTT_GLOSS) a glow template adds, nullptr without a usable one.
  CTexture *GetGlowMap(SRenderShaderResources *pRes);
  //! The environment cube map of a cube map template: the material's EFTT_CUBEMAP, else the
  //! default cube textures/defaults/defaultcm; nullptr without either.
  CTexture *GetEnvCubeMap(SRenderShaderResources *pRes);
  //! The sky box and layers of a CRESky element drawn with a sky shader (CShaderManager::FindSky).
  void DrawSkyItem(const SRenderItem &it);
  //! The particle sprites of the scene (EF_AddSpriteToScene): their order among the blended objects (d3d12_SpriteSort).
  void SortSprites(SpriteOrder::SRun &Run) const;
  //! Those from Order.nNext up to nEnd.
  void DrawSprites(SpriteOrder::SRun &Order, int nEnd);
  //! d3d12_DumpFrame: one line per render item, then one per draw with what the draw got.
  void DumpItem(int nIndex, const SRenderItem &it, int eList);
  void DumpDraw(const SDrawConstants &dc, const SPipelineKey &Key, const CTexture *pTex);

  struct SFileClose
  {
    void operator()(FILE *f) const { fclose(f); }
  };
  std::unique_ptr<FILE, SFileClose> m_pFrameDump; //!< open for the frame being dumped (d3d12_DumpFrame)
  std::unique_ptr<FILE, SFileClose> m_pGpuTimes;  //!< XRenderD3D12_gpu.txt, open while d3d12_GpuTimes is on
  std::unique_ptr<FILE, SFileClose> m_pFrameLog;  //!< XRenderD3D12_frames.txt, open while d3d12_FrameLog is on
  double m_fFrameLogLast = 0;               //!< d3d12_FrameLog: when the last frame ended (CpuMs; 0: none yet)
  bool m_bFrameLogProfiles = false;         //!< d3d12_FrameLog 2 turned the engine's frame profiler on
  uint32 m_nFrameLogDisplayLookups = 0;     //!< d3d12_FrameLog: the device's display lookups at the last frame's line
  double m_fFrameLogDisplayMs = 0;          //!< and their ms
  double m_fFrameEndEf3DMs = 0;             //!< d3d12_FrameLog: the CPU's time in the main view's EF_EndEf3D
  //! Of it, in the engine's DrawLowDetail: for the water's reflection, the sun's cascades, the
  //! environment cubes.
  enum { LD_WATER, LD_CASCADES, LD_ENVCUBES, LD_BEHIND, LD_NUM };
  double m_fFrameLowDetailMs[LD_NUM] = {};

  int m_nSceneFlags = 0;                    //!< SHDF_* of the EF_EndEf3D being drawn
  CTexture *m_pDetailTexture = nullptr;     //!< GetDetailTexture (one reference)
  CTexture *m_pDefaultCube = nullptr;       //!< GetEnvCubeMap without a cube of the material (one reference)
  //! The textures of a sky shader: its box's <name>_5 (the top), <name>_12 (the sides x = 32 and
  //! y = -32), <name>_34 (the sides x = -32 and y = 32), and one per layer; one reference each.
  struct SSkyBoxTextures
  {
    std::string Name;                       //!< the sky shader
    CTexture *pTex[3] = {};
    std::vector<CTexture *> Layers;         //!< SSkyShader::Layers
  };
  std::vector<SSkyBoxTextures> m_SkyBoxes;  //!< DrawSkyItem, the sky shaders used so far
  int m_nSceneSkyBox = -1;                  //!< the m_SkyBoxes entry the scene's sky drew, -1 none (the water reflects it)
  float m_fSceneSkyZ1 = 0;                  //!< where its sides end (DrawSkyItem)
  float m_fSceneSkyAlpha = 1;
  float m_fSceneSkyTurn[2] = { 1, 0 };     //!< the first row of its Turn (DrawSkyItem: the level's sky box angle; the water reflects it so)
  Matrix44 m_NearestProj;                   //!< FOB_NEAREST objects

  //////////////////////////////////////////////////////////////////////////
  // Upscale.cpp: the upscaler of the main view (d3d12_Upscaler, Upscaler.h)

  //! At the start of the main view's 3D scene (BeginScene3D): with an upscaler, its scene targets
  //! bound, the frame's jitter and the camera of the frame before for the motion vectors.
  void BeginUpscale();
  //! After the main view's 3D scene (EF_EndEf3D), before the screen effects: its picture upscaled
  //! into the back buffer, which is bound again (its depth buffer cleared).
  void UpscaleScene();
  //! The upscaler of d3d12_Upscaler for the back buffer's size with the scene targets of
  //! d3d12_UpscaleMode, made when they changed; false: none.
  bool UpdateUpscaler();
  void ReleaseUpscaler();
  //! The main view's upscaler for r_DisplayInfo (UpscaleInfo).
  struct SUpscaleInfo
  {
    const char *szWanted = "none";      //!< d3d12_Upscaler
    const char *szName = nullptr;       //!< the upscaler and its version, nullptr without one
    const char *szMode = nullptr;       //!< its d3d12_UpscaleMode
    int nRenderWidth = 0, nRenderHeight = 0;   //!< the size the 3D scene is drawn at
    bool bThisFrame = false;            //!< it made this frame's picture (a frame with the 3D scene)
    bool bHdr = false;                  //!< it takes the HDR scene's light (d3d12_UpscaleHdr)
  };
  SUpscaleInfo UpscaleInfo() const;
  //! The scene's pixels per pixel of the back buffer while the main view draws into the scene
  //! targets, else 1.
  void GetSceneScale(float &sx, float &sy) const;
  //! The view of the frame without its translation times the sky's projection (DrawSkyItem).
  Matrix44 GetSkyViewProj() const;
  //! m_Reproject from the current camera and the frame before's.
  void UpdateReprojection();
  //! mPrevWorldViewProj of a draw whose vertices stay where they are in the world: its
  //! mWorldViewProj with the camera of the frame before (while upscaling).
  void SetStaticMotion(SDrawConstants &dc) const;
  //! The same for an object at World: where it was in the frame before when it has an identity
  //! that lasts (a character, a permanent object), else as static; the first person objects
  //! (bNearest) move with the camera, so not on the screen.
  void SetObjectMotion(SDrawConstants &dc, const CCObject *pObj, const Matrix44 &World, bool bNearest);
  //! CCObject::RemovePermanent: the matrices kept of pObj go.
  void ForgetObjectMotion(const CCObject *pObj);

  std::unique_ptr<IUpscaler> m_pUpscaler;
  std::string m_UpscalerName;               //!< the d3d12_Upscaler m_pUpscaler was made for (or not)
  int m_nUpscalerWidth = 0, m_nUpscalerHeight = 0;   //!< the back buffer's size it was made for
  int m_nUpscalerVersion = 0;               //!< the d3d12_UpscaleVersion it was made with
  bool m_bUpscalerHdrInput = false;         //!< it was made for the HDR scene's light (d3d12_UpscaleHdr with r_HDRRendering)
  int m_nUpscaleMode = -1;                  //!< EUpscaleMode of the scene targets, -1 none
  bool m_bUpscaleHdr = false;               //!< their colour is D3D12_HDR_FORMAT
  int m_nUpscaleOutputSRV = -1;             //!< the upscaler's output in the texture table
  int m_nUpscaleColorSRV = -1;              //!< the scene's colour (shown stretched when the upscale fails)
  int m_nUpscaleDepthSRV = -1;              //!< the scene's depth as R32_FLOAT (d3d12_UpscaleDebug 2)
  bool m_bUpscaling = false;                //!< BeginUpscale .. UpscaleScene
  bool m_bUpscaleReset = true;              //!< the next upscale starts without history (a new upscaler or mode)
  bool m_bUpscaleHistoryReset = false;      //!< this frame's starts without history
  int m_nUpscaleFrames = 0;                 //!< the frames upscaled (the jitter's index)
  int m_nUpscaledFrame = -1;                //!< m_nFrames of the last one
  float m_UpscaleJitter[2] = {};            //!< this frame's jitter, render pixels
  Matrix44 m_PrevViewProj;                  //!< the main view's camera in the frame upscaled before
  Matrix44 m_PrevSkyViewProj;               //!< its sky's (GetSkyViewProj)
  Vec3 m_vPrevCameraPos = Vec3(0, 0, 0);
  float m_fPrevFovY = 0;                    //!< the vertical field of view then
  int m_nCutFrame = -1;                     //!< m_nFrames whose main view cut to another shot (NoteCameraCut, IsCameraCut)
  int m_nCutCheckFrame = -1;                //!< m_nFrames of the main view NoteCameraCut saw last (-1: none yet)
  float m_vCutPos[3] = {};                  //!< that view's camera: its position
  float m_vCutDir[3] = {};                  //!< and the direction it looks along
  //! At the main scene's start (BeginMainScene), once a frame: whether its camera cut from the main view's before
  //! (CameraCut.h, d3d12_CutReset); the frame dump says so.
  void NoteCameraCut();
  Matrix44 m_Reproject;                     //!< a clip position of this frame's camera to the frame before's
  //! The world matrices of an object with an identity that lasts, by m_pCharInstance or the
  //! permanent CCObject.
  struct SObjectMotion
  {
    Matrix44 Prev, Cur;                     //!< in the frame nFrame and the one before
    int nFrame = -1;                        //!< m_nFrames of Cur
    bool bPrev = false;                     //!< Prev is of the frame upscaled before
  };
  std::unordered_map<const void *, SObjectMotion> m_ObjectMotion;
  // Reactive.cpp: the upscaler's reactive mask (d3d12_UpscaleReactive).
  bool EnsureReactiveTargets();
  //! Before the particles of the main view: the upscaler's scene as it is before the first ones, for the mask.
  void KeepSceneForReactive();
  //! Before the upscale: the mask, readable; nullptr with none kept this frame.
  ID3D12Resource *MakeReactiveMask();
  void ReleaseReactive();
  struct SReactiveState
  {
    CD3D12Texture *pColor = nullptr, *pDepth = nullptr;   //!< the scene kept, its depth for the upscaler
    CD3D12Texture *pMask = nullptr;                       //!< R8_UNORM
    ComPtr<ID3D12Resource> pSceneColor, pSceneDepth;      //!< the scene's targets the table is of
    int nTable = -1;
    int nFrame = -1;                                      //!< the frame kept
  };
  SReactiveState m_Reactive;
  ICVar *m_pUpscalerVar = nullptr;          //!< d3d12_Upscaler

  //////////////////////////////////////////////////////////////////////////
  // PostAA.cpp: the anti-aliasing of the main view without an upscaler (d3d12_AA)

  //! d3d12_AA: none, or the anti-aliasing of the finished picture.
  enum class EAntiAlias : uint8
  {
    None,
    Fxaa,                                   //!< FXAA (Shaders/Fxaa.hlsli)
    Smaa,                                   //!< SMAA 1x (third_party/smaa; Shaders/Smaa.hlsli, SmaaBlend.hlsli)
    Cmaa2,                                  //!< CMAA2 (third_party/cmaa2; Shaders/AntiAliasCmaa2.hlsl)
    Taa,                                    //!< TAA, the upscaler of the display's size (UpscalerTaa.cpp, Shaders/Taa.hlsli)
    Msaa2,                                  //!< MSAA with 2, 4, 8 samples (Msaa.cpp, Shaders/Msaa.hlsli)
    Msaa4,
    Msaa8,
  };
  //! What d3d12_AA asks for; an unknown value is logged once and acts as None.
  EAntiAlias AntiAliasing();
  //! After the main view's EndMainScene, before the render mode and the screen effects: the anti-aliasing of the
  //! finished picture (FXAA, SMAA, CMAA2) from a copy of the back buffer into it, the highlight layer too. Not with an upscaler
  //! that gathers the frames (FSR anti-aliases), nor for TAA (an upscaler of the display's size: UpscaleScene).
  void DrawPostAA();
  //! SMAA 1x's first two passes, compute kernels (Shaders/AntiAliasSmaa.hlsl) at the quality nQuality (0..3) over the
  //! copy pCopy (w x h) of the picture: its edges into m_pSmaaEdges, its blending weights into m_pSmaaWeights, both left
  //! in PIXEL_SHADER_RESOURCE for the blending pass. False: not available (the kernels, the targets).
  bool DrawSmaaPasses(ID3D12Resource *pCopy, int w, int h, int nQuality);
  //! SMAA's targets and tables (bAll: its precomputed textures too).
  void ReleaseSmaa(bool bAll);
  //! CMAA2's kernels (Shaders/AntiAliasCmaa2.hlsl, the wide root signature) at the quality nQuality (0..3) over the copy
  //! pCopy (w x h; B8G8R8A8_UNORM or R8G8B8A8_UNORM) of the picture: the copy into m_pCmaa2Color, which they anti-alias
  //! in place; it and its edges m_pCmaa2Edges left in PIXEL_SHADER_RESOURCE for the pass. False: not available (the
  //! kernels, the format's typed UAV stores, the targets).
  bool DrawCmaa2Passes(ID3D12Resource *pCopy, int w, int h, int nQuality);
  //! CMAA2's targets, working buffers and table.
  void ReleaseCmaa2();
  //! For r_DisplayInfo without an upscaler: "none", or the anti-aliasing and its quality ("FXAA (High)", "TAA (High, HDR
  //! input)"), and when this frame did not get it.
  std::string PostAAInfo();
  //! pCopy as a target of the highlight layer's size and format (made again when the layer's size changed). False: none.
  bool EnsureLayerCopy(CD3D12Texture *&pCopy);
  //! The highlight layer into pCopy (EnsureLayerCopy), for a pass over the scene that writes the layer anew from it.
  void CopyLayer(CD3D12Texture *pCopy);
  void ReleasePostAA();

  ICVar *m_pAAVar = nullptr;                //!< d3d12_AA
  std::string m_AAWarned;                   //!< the unknown d3d12_AA logged last
  bool m_bAAUpscalerLogged = false;         //!< "the upscaler anti-aliases" logged (until d3d12_AA or the upscaler changes)
  CD3D12Texture *m_pAaLayer = nullptr;      //!< with the highlight layer: its copy before the pass
  EAntiAlias m_ePostAA = EAntiAlias::None;  //!< the anti-aliasing the picture of m_nPostAAFrame got
  int m_nPostAAFrame = -1;                  //!< m_nFrames of the last frame anti-aliased
  bool m_bAAFailedLogged = false;           //!< "not available" logged (until it works again)
  CD3D12Texture *m_pSmaaEdges = nullptr;    //!< SMAA's edges (R8G8_UNORM, the display's size)
  CD3D12Texture *m_pSmaaWeights = nullptr;  //!< its blending weights (R8G8B8A8_UNORM)
  CD3D12Texture *m_pSmaaArea = nullptr;     //!< its precomputed area texture (third_party/smaa/Textures/AreaTex.h)
  CD3D12Texture *m_pSmaaSearch = nullptr;   //!< and search texture (SearchTex.h)
  int m_nSmaaTables = -1;                   //!< the descriptor tables of its two kernels (AllocRange)
  ComPtr<ID3D12Resource> m_pSmaaSource;     //!< the copy of the picture the edges kernel's table has
  CD3D12Texture *m_pCmaa2Color = nullptr;   //!< CMAA2's picture (typeless; t0 its sRGB view, u0 its UNORM view; m_nSRV UNORM)
  CD3D12Texture *m_pCmaa2Edges = nullptr;   //!< its edges (R8_TYPELESS, half the width: u1 R8_UINT; m_nSRV R8_UNORM)
  CD3D12Texture *m_pCmaa2Heads = nullptr;   //!< the heads of its lists of colours, one a 2 x 2 quad (R32_UINT)
  CD3D12Resource m_pCmaa2Buffers[5];  //!< its shapes, quads, colours, counters and indirect arguments (u2, u3, u4, u6, u7)
  int m_nCmaa2Table = -1;                   //!< the wide table of its kernels (AllocRange)
  bool m_bCmaa2Cleared = false;             //!< its counters cleared since its buffers were made

  //////////////////////////////////////////////////////////////////////////
  // Msaa.cpp: MSAA of the main view's scene (d3d12_AA msaa2, msaa4, msaa8)

  //! The samples of d3d12_AA's MSAA (2, 4, 8); 0 for another anti-aliasing.
  static int MsaaSamples(EAntiAlias eAA);
  //! In BeginMainScene, the main view's target bound (the HDR target, the back buffer): with MSAA in d3d12_AA, and
  //! not in an upscaler's scene (FSR anti-aliases, the path tracer's G-buffer has a sample a pixel), the device's
  //! multisampled targets (CD3D12Device::SetMsaaTargets) bound in the main view's place; else they are released.
  void BeginMsaa();
  //! With MSAA, when draws wrote its depth buffer since the last: the nearest samples into the main view's
  //! (GetMainDepth), for what reads it in the scene (the sun's mask by rays, the ambient occlusion, the water's copy).
  void ResolveMsaaDepth();
  //! With MSAA its colour so far into the main view's (EndMsaa draws over it again), for a copy compared with the end's
  //! (CopyVolumetricCover).
  void ResolveMsaaColor();
  //! In EndMainScene: MSAA's colour into the main view's (Msaa.hlsli: the mean of the samples' display light, the HDR
  //! target's tone mapped for it), its depth (ResolveMsaaDepth), the main view's own targets bound again.
  void EndMsaa();
  //! MSAA's passes, views and the device's targets.
  void ReleaseMsaa();
  //! The root signature and the pipelines of the resolve's passes (Msaa.hlsl), made at the first. False: not made.
  bool EnsureMsaaPasses();
  //! The pass of the depth (bDepth) or the colour: the multisampled target into the main view's.
  void DrawMsaaResolve(bool bDepth);

  ComPtr<ID3D12RootSignature> m_pMsaaRoot;  //!< the passes': b0 SMsaaConstants (root constants), tables of t0 and t1 (pixel shader)
  ComPtr<ID3D12PipelineState> m_pMsaaColorPSO[2];   //!< the colour's into the back buffer's format, the HDR target's
  ComPtr<ID3D12PipelineState> m_pMsaaDepthPSO;
  bool m_bMsaaPassesFailed = false;         //!< not made (until ReleaseMsaa)
  int m_nMsaaColorSRV = -1;                 //!< the multisampled colour's view (TEXTURE2DMS)
  int m_nMsaaDepthSRV = -1;                 //!< the multisampled depth's (R24_UNORM_X8_TYPELESS)
  uint32 m_nMsaaSRVGeneration = 0;          //!< CD3D12Device::GetMsaaGeneration of the views' targets
  bool m_bMsaaDepthDirty = false;           //!< the multisampled depth written since ResolveMsaaDepth
  int m_nMsaaFrame = -1;                    //!< m_nFrames of the last main scene with MSAA
  const char *m_szMsaaOff = nullptr;        //!< why the last main scene had none of what d3d12_AA asks for
  bool m_bMsaaLogged = false;               //!< m_szMsaaOff logged (until it works again or d3d12_AA has none)

  //////////////////////////////////////////////////////////////////////////
  // AmbientOcclusion.cpp: the ambient occlusion of the main view (d3d12_AO, AmbientOcclusion.h)

  //! Before the main view's opaque list (pItems): with d3d12_AOApply 1 the ambient light's target,
  //! cleared, bound for its draws to write the ambient light's part of their colour into
  //! (CD3D12Device::BindAmbient), and the share of a baked light (m_AOBakedShare) from the list's
  //! shadows on the terrain.
  void BeginAOTarget();
  //! After the main view's opaque list, before the first person objects: the backend's occlusion of
  //! what the depth buffer holds, as a factor (AoResolve.hlsl) the scene drawn so far is multiplied by,
  //! or with the ambient light's target the light it takes from the scene (subtracted).
  void DrawAmbientOcclusion();
  //! d3d12_AODebug: the factor over the whole picture in grey, the ambient light or the light taken
  //! (after EndMainScene).
  void DrawAODebug();
  //! The main view is drawn, in a frame, into its own targets: not its reflection, sprites, shadow
  //! maps, cubes or heat vision.
  bool IsAOView();
  //! The backend of d3d12_AO for the main view's depth buffer, size and d3d12_AOApply, made when they
  //! changed; false: none.
  bool UpdateAO();
  //! bForget false: what it was made for stays known, so that a backend that failed is not made
  //! again every frame.
  void ReleaseAO(bool bForget = true);

  std::unique_ptr<IAmbientOcclusion> m_pAO;
  std::string m_AOName;                     //!< the d3d12_AO m_pAO was made for (or not; AO_NAME_GI: the rays' GI)
  ComPtr<ID3D12Resource> m_pAODepth;        //!< the depth buffer it reads (held, so that a new one is never at its address)
  int m_nAOWidth = 0, m_nAOHeight = 0;
  int m_nAOApply = 0;                       //!< the d3d12_AOApply it was made for (0 or 1)
  bool m_bAOGI = false;                     //!< m_pAO is the rays' GI (d3d12_RTGI): m_pAOOutput the ambient light's factor
  CD3D12Texture *m_pAOOutput = nullptr;     //!< the backend's visibility (R8_TYPELESS), with m_bAOGI the factor (R16G16B16A16_FLOAT)
  CD3D12Texture *m_pAOFactor = nullptr;     //!< the resolve's factor (R8G8B8A8_UNORM, an SRV in the texture table)
  CD3D12Texture *m_pAOAmbient = nullptr;    //!< d3d12_AOApply 1: the ambient light (D3D12_AMBIENT_FORMAT, a render target;
                                            //!< PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE outside BeginAOTarget .. DrawAmbientOcclusion)
  CD3D12Texture *m_pAOTaken = nullptr;      //!< d3d12_AOApply 1: the light the occlusion takes (R16G16B16A16_FLOAT, an SRV)
  bool m_bAOAmbientBound = false;           //!< m_pAOAmbient is bound (BeginAOTarget .. DrawAmbientOcclusion)
  float m_AOBakedShare[3] = { 0.5f, 0.5f, 0.5f };   //!< DF2_AO_BAKED's share (SFrameConstants::vMipBias.yzw)
  int m_nAOResolveTable = -1;               //!< the resolve's descriptor tables (CD3D12Descriptors::AllocRange)
  int m_nAOFrames = 0;                      //!< the frames with ambient occlusion (the noise's index)
  int m_nAODrawnFrame = -1;                 //!< m_nFrames of the last one (DrawAODebug)
  ICVar *m_pAOVar = nullptr;                //!< d3d12_AO

  //////////////////////////////////////////////////////////////////////////
  // RayTracing.cpp: the scene for rays (RayTracing.h, d3d12_RT*)

  //! The device has rays and a cvar wants them.
  bool WantsRays() const;
  //! The scene for rays has what is out of the main view too (d3d12_RTOffscreen).
  bool WantsOffscreenRays() const;
  //! The rays' mask for the shaders: d3d12_RTMask's kinds, 0x100 with d3d12_RTShadows.
  uint32 RayMask() const;
  //! d3d12_AO rt on a device with rays (RayAO.cpp).
  bool WantsRayAO() const;
  //! d3d12_RTGI on a device with rays, with d3d12_AOApply 1 (RayAO.cpp, in place of d3d12_AO).
  bool WantsRayGI() const;
  //! d3d12_RTReflections with d3d12_RTReflectionSurfaces on a device with rays: the draws that reflect a cube map
  //! (DF_CUBE0) trace rays in its place (General.hlsl's XR_RAY_REFL).
  bool WantsRaySurfaces() const;
  //! d3d12_RTLightShadows on a device with rays: the main view's draws lit by point lights trace rays towards
  //! them (General.hlsl's XR_RAY_LIGHT).
  bool WantsRayLights() const;
  //! The view's fields of a compute pass with rays over the main view's depth buffer (RayView.hlsli):
  //! the camera and the world positions at a view depth across the view (the jitter apart).
  void GetRayView(float vCameraPos[4], float vRayX[4], float vRayY[4], float vRayO[4]) const;
  //! Before the main view's opaque list is drawn (not its reflection, sprites, shadow maps, cubes or
  //! heat vision; the first such view of a frame): its draws make the scene for rays (a walk over
  //! Opaque, m_bRayCaptureWalk: DrawLeafItem sets each draw up without its lights, DrawGeometry hands
  //! it to the scene and draws nothing; the far vegetation sprites drawn by the 3D engine for it;
  //! then the objects fading in or out of Blended, SRenderItem::bFade, as drawn opaque),
  //! with the water reflection's, and its builds go to the GPU (on the compute queue, which the
  //! frame's list waits for at the first draw or pass with rays). bTraced: the view draws with rays
  //! (a water surface), else only the static BLAS are built. Without a cvar that wants rays the
  //! scene's memory goes.
  void BuildRayScene(std::span<const SRenderItem> Opaque, std::span<const SRenderItem> Blended, bool bTraced);
  //! The sun's cascades draw the scene of a camera towards the sun or the live casters (Items): with
  //! d3d12_RTOffscreen their parts join the scene for rays, walked by BuildRayScene after the main
  //! view's (those it has too left out); with d3d12_RTSunShadows the live casters' are XR_RAY_LIVE
  //! there.
  void NoteRayOffscreenItems(std::span<const SRenderItem> Items);
  //! With d3d12_RTSunShadows: Items' parts XR_RAY_LIVE in the scene for rays (the static casters of
  //! the full set, d3d12_StaticCasters).
  void NoteRayLiveParts(std::span<const SRenderItem> Items);
  //! A leaf item of a class that BuildRayScene walks (not the weapon in the hands, not a light pass).
  static bool IsRayWalked(const SRenderItem &it);
  //! This frame's TLAS for a draw or pass that traces rays, the frame's list from here on after its
  //! builds; 0 when there is none.
  D3D12_GPU_VIRTUAL_ADDRESS UseRayScene();
  //! d3d12_RTDebug: the scene for rays seen from the main view's camera, over the whole picture
  //! (after EndMainScene).
  void DrawRayDebug();

  //////////////////////////////////////////////////////////////////////////
  // RaySun.cpp: the sun's shadow by rays (d3d12_RTSunShadows)

  //! d3d12_RTSunShadows is on and can be: rays, the depth prepass and the cascades.
  bool WantsRaySun() const;
  bool WantsRayLive() const;                //!< something traces rays towards the sun that only the live casters (XR_RAY_LIVE) stop
  //! In the main view's opaque list after the depth prepass (DrawItems): the mask of the sun's
  //! visibility at the surfaces of the depth buffer, which the list's receivers of the cascades take
  //! (SPipelineKey::bCascades 3) until EndRaySunMask.
  void DrawRaySunMask();
  //! After the main view's opaque list: the mask no longer read.
  void EndRaySunMask();
  //! m_RaySun's targets and views for nWidth x nHeight, made when it changes. False: none.
  bool EnsureRaySunTargets(int nWidth, int nHeight);
  //! With d3d12_RTSunDenoise 2, m_RaySun.Ffx's targets and tables at m_RaySun's size (after EnsureRaySunTargets).
  //! False: AMD FidelityFX Denoiser is not built in or the device or the memory refuse it (logged once; the
  //! renderer's own denoise instead).
  bool EnsureRaySunFfx();
  void ReleaseRaySunFfx();
  //! After CSTrace (a ray a pixel, its rays readable): FidelityFX Denoiser's kernels for each set of casters, the mask
  //! from them (DrawRaySunMask; rc its constants, w x h the depth buffer's pixels).
  void DenoiseRaySunFfx(D3D12_GPU_VIRTUAL_ADDRESS FrameCB, const SRaySunConstants &rc, int w, int h);
  void ReleaseRaySun();

  struct SRaySunState
  {
    CD3D12Texture *pRays = nullptr;         //!< CSTrace's rays (R16G16B16A16_FLOAT, UNORDERED_ACCESS)
    CD3D12Texture *pHistory[2] = {};        //!< the history, this frame's and the frame before's (R16G16B16A16_FLOAT, NON_PIXEL_SHADER_RESOURCE)
    int nHistory = 0;                       //!< pHistory's current one
    CD3D12Texture *pMask = nullptr;         //!< the mask (R32G32_FLOAT, PIXEL_SHADER_RESOURCE)
    int nTables[4] = { -1, -1, -1, -1 };    //!< the kernels' UAV tables (RaySun.cpp)
    int nWidth = 0, nHeight = 0;
    ComPtr<ID3D12Resource> pDepth;          //!< the depth buffer nDepthSRV is of (kept: a new one is never at its address)
    int nDepthSRV = -1;
    float PrevViewProj[16] = {};            //!< the view's world to clip of the last mask
    float PrevJitter[2] = {};               //!< and its jitter (SFrameConstants::vJitter.xy)
    int nFrame = -1;                        //!< m_nFrames of the last mask with a history (-1: none to blend into)
    bool bActive = false;                   //!< the opaque list reads the mask (DrawRaySunMask .. EndRaySunMask)
    //! With d3d12_RTSunDenoise 2, AMD FidelityFX Denoiser's shadows denoiser (Shaders/RaySunFfx.hlsl): its
    //! textures, all in UNORDERED_ACCESS between the frames.
    struct SFfx
    {
      CD3D12Texture *pNormals = nullptr;      //!< CSInputs' normals (R10G10B10A2_UNORM)
      CD3D12Texture *pDepth[2] = {};          //!< and depth (R32_FLOAT), this frame's and the frame before's (nCur)
      CD3D12Texture *pTiles = nullptr;        //!< CSPrepare's bit masks (R32_UINT, a texel for 8 x 4 pixels)
      CD3D12Texture *pMeta = nullptr;         //!< CSClassify's tiles (R32_UINT, a texel for 8 x 8 pixels)
      CD3D12Texture *pReprojected = nullptr;  //!< its history and variance (R16G16_FLOAT)
      CD3D12Texture *pFiltered = nullptr;     //!< CSFilter's first pass (R16G16_FLOAT)
      CD3D12Texture *pMoments[2][2] = {};     //!< for each set of casters the moments (R16G16B16A16_FLOAT), [nCur] this frame's
      CD3D12Texture *pHistory[2] = {};        //!< for each set the history: CSFilter's second pass (R16G16_FLOAT)
      CD3D12Texture *pDenoised[2] = {};       //!< for each set its third pass (R16G16_FLOAT)
      int nTables[12];                        //!< the kernels' UAV tables (RaySun.cpp)
      int nCur = 0;
      int nFrame = -1;                        //!< m_nFrames of the last denoise (-1: none, a first frame)
      int nSets = 0;                          //!< its sets of casters (1: all, 2: and the live ones)
      bool bFailed = false;                   //!< not to be had (logged)
      SFfx() { std::fill(std::begin(nTables), std::end(nTables), -1); }
    } Ffx;
  };
  SRaySunState m_RaySun;

  //////////////////////////////////////////////////////////////////////////
  // PathTrace.cpp: the path tracer of the main view's lighting (d3d12_PathTracing)

  //! d3d12_PathTracing on a device with rays and with r_HDRRendering (it wants the scene for rays with what is out of
  //! the view).
  bool WantsPathTracing() const;
  //! The main view's lights for the path tracer (Lights, the scene's), once a frame before its opaque
  //! list: SPTLight in per frame memory (m_PathTrace.nLights); a "pt lights:" line in the frame dump.
  void UpdatePathLights(std::span<CDLight *const> Lights);
  //! d3d12_PTDecalLight: a draw of the main view lit by its light map after this frame's paths (Draw3D.cpp; a decal
  //! blended over the hull it lies on) gets the G-buffer and the composite's sun (SDrawExt::nPathDecal, General.hlsl's
  //! PathDecalFactor): its light map's light times the paths' light of the lit surface under it over the raster's.
  void SetPathDecalLight(SDrawConstants &dc) const;
  //! The path tracer's views of d3d12_RTDebug (XR_RAY_DEBUG_PT_*): they want the frame's lights too.
  bool WantsPathDebug() const;
  //! SPathShade of Shaders/PathShade.hlsli (its fields there) from the frame and the cvars.
  struct SPathShadeParams
  {
    float vSun[3];
    float vSky[3];      //!< the sky's light where a path leaves the scene
    float vBakeLight[3]; //!< the light baked into the terrain on a lit open face towards the sun, each channel
    float fLamps, fEmission, fDelight, fLightGap;
    float fBakedFalloff; //!< d3d12_PTBakedFalloff (0: the lamps baked into the light maps fall off as the dynamic ones)
    float fLampSize;     //!< d3d12_PTLampSize: a lamp's radius as a share of its light's (0: a point)
    uint32 nLights;
  };
  void GetPathShade(SPathShadeParams &P) const;
  //! The view the path tracer lights: the main view's 3D scene in its HDR scene targets (no reflection, cube, sprite or
  //! shadow map, no heat vision), with d3d12_PathTracing.
  bool IsPathView();
  //! Around the main view's opaque list (Scene.cpp): its G-buffer (Shaders/PathGBuffer.hlsli) made for the scene's size,
  //! cleared and bound to its draws (CD3D12Device::BindPathTargets) in the path tracer's view; then unbound, readable
  //! (PATH_READ). EndPathTargets also at the end of the main scene.
  void BeginPathTargets();
  void EndPathTargets();
  //! The G-buffer for the scene's size (made again when it changes); false: none.
  bool UpdatePathTargets();
  void ReleasePathTargets();
  //! d3d12_PTDebug: the G-buffer or the paths' light over the whole back buffer (RayDebug.hlsl, XR_RAY_DEBUG_GB_*).
  void DrawPathDebug();
  //! After the main view's opaque list wrote the G-buffer (Scene.cpp): the paths (Shaders/PathTrace.hlsl: CSTrace,
  //! CSTemporal, CSFilter; with d3d12_PTDenoiser nrd NVIDIA NRD in CSTemporal's place, Shaders/PathNrd.hlsl and
  //! NrdHost.cpp) and the highlights (CSSpecular), then their light and the sun's added to the scene's colour
  //! (Shaders/PathComposite.hlsl).
  void DrawPathTrace();
  //! The kernels' textures for w x h (made again when it changes); false: none.
  bool UpdatePathKernels(int w, int h);
  void ReleasePathKernels();
  //! NRD's textures, CSPack's table and NRD's instance for w x h (with the kernels' textures); false, logged once, when
  //! NRD is not built in or not available.
  bool CanTracePaths();
  bool UpdatePathNrd(int w, int h);
  void WritePathTraceUAV(int nSlot, ID3D12Resource *pResource, const D3D12_UNORDERED_ACCESS_VIEW_DESC &View);
  void ReleasePathNrd();
  //! With d3d12_PTCache, the radiance cache's buffer (Shaders/PathCache.hlsli), u3 of CSTrace's table; false, logged once:
  //! none (the paths without it).
  bool UpdatePathCache();
  void ReleasePathCache();

  struct SPathTraceState
  {
    D3D12_GPU_VIRTUAL_ADDRESS nLights = 0;  //!< this frame's SPTLight array (per frame memory; 0: none made)
    uint32 nLightCount = 0;                 //!< its lights
    int nLightsFrame = -1;                  //!< m_nFrames it was made in
    CD3D12Texture *pAlbedo = nullptr;       //!< the G-buffer (D3D12_PT_ALBEDO_FORMAT, D3D12_PT_NORMAL_FORMAT, D3D12_PT_SUN_FORMAT,
    CD3D12Texture *pNormal = nullptr;       //!< D3D12_PT_SPECULAR_FORMAT, D3D12_PT_LIGHTMAP_FORMAT; render targets)
    CD3D12Texture *pSun = nullptr;
    CD3D12Texture *pSpecular = nullptr;
    CD3D12Texture *pLightmap = nullptr;
    bool bBound = false;                    //!< BeginPathTargets .. EndPathTargets
    int nGBufferFrame = -1;                 //!< m_nFrames the main view's opaque list wrote it in
    bool bTraceDue = false;                 //!< EndPathTargets .. DrawPathTrace (once after the list that wrote it)
    bool bNoHdrLogged = false;              //!< the log has it that d3d12_PathTracing waits for r_HDRRendering
    // DrawPathTrace's (UNORDERED_ACCESS between the frames; with their views in the texture table)
    CD3D12Texture *pRays = nullptr;         //!< CSTrace's paths
    CD3D12Texture *pHistory[2] = {};        //!< this frame's history and the frame before's
    CD3D12Texture *pFrames[2] = {};         //!< the frames in them
    CD3D12Texture *pLight = nullptr;        //!< CSFilter's light, the composite's
    CD3D12Texture *pHighlights = nullptr;   //!< CSSpecular's highlights, the composite's; with bAlias in pRays' memory
    bool bAliasWanted = false;              //!< d3d12_PTAlias as the targets were made with it
    bool bAlias = false;                    //!< pHighlights is pRays' alias (and pNrdIn[0] pLight's where IsAlias)
    int nHistory = 0;                       //!< pHistory's current one
    int nTables[5] = { -1, -1, -1, -1, -1 }; //!< the kernels' UAV tables
    int nDepthSRV = -1;                     //!< the depth buffer in the texture table
    ComPtr<ID3D12Resource> pDepth;          //!< and the buffer it views
    int nVelocitySRV = -1;                  //!< the scene's motion vectors in the texture table (NRD's)
    ComPtr<ID3D12Resource> pVelocity;       //!< and the target it views
    // With d3d12_PTDenoiser nrd (UpdatePathNrd; UNORDERED_ACCESS between the frames)
    CD3D12Texture *pHitDistance = nullptr;  //!< CSTrace's hit distance of the first bounce (u2 of its table)
    CD3D12Texture *pNrdIn[4] = {};          //!< CSPack's: NRD's IN_DIFF_RADIANCE_HITDIST, IN_NORMAL_ROUGHNESS, IN_VIEWZ, IN_MV
    CD3D12Texture *pNrdOut = nullptr;       //!< NRD's OUT_DIFF_RADIANCE_HITDIST
    int nNrdTable = -1;                     //!< CSPack's UAV table
    int nNrdFrame = -1;                     //!< m_nFrames NRD last denoised (-1: never; its history starts again)
    bool bNrdFailed = false;                //!< NRD is not available at this size (logged)
    // With d3d12_PTCache (UpdatePathCache; UNORDERED_ACCESS between the frames)
    CD3D12Resource pCache;                  //!< the radiance cache (PathCache.hlsli: its keys, samples and light)
    int nCacheTable = -1;                   //!< the table of CSTrace whose u3 views it
    int nCacheFrame = -1;                   //!< m_nFrames it was last brought up to date in (-1: its light starts again)
    bool bCacheFailed = false;              //!< not to be had (logged)
    float PrevViewProj[16] = {};            //!< the view's world to clip of the last frame traced
    float PrevJitter[2] = {};               //!< and its jitter
    int nFailedFrame = -1;                  //!< m_nFrames its kernels' targets were not to be had in (CanTracePaths), at this size
    int nFailedWidth = 0, nFailedHeight = 0;
    int nHistoryFrame = -1;                 //!< m_nFrames of the last frame traced (-1: no history)
    int nLightFrame = -1;                   //!< m_nFrames pLight and pHighlights were made in
    float vCompositeSun[4] = {};            //!< the composite's sun's light (rgb) and its d3d12_PTShadeFloor (w: 1 a frame with the sun, 2 one without, 0 none)
    int nAccumulated = 0;                   //!< the frames in the history (the reference's, while the view stays)
    uint32 nSettingsKey = 0;                //!< the settings the history was traced with
    bool bReference = false;                //!< it was the reference's
    // How the last frame traced was (r_DisplayInfo)
    const char *szDenoiser = "";            //!< "NRD", "simple" or "none"
    int nBounces = 0;                       //!< its paths' bounces
    bool bCache = false;                    //!< with the radiance cache
    bool bCheckerboard = false;             //!< the paths of half the pixels
  };
  SPathTraceState m_PathTrace;

  //////////////////////////////////////////////////////////////////////////
  // Water.cpp

  //! Key and constants of a water surface (eDC_Water): the water program over the copy of the
  //! scene drawn so far (made before the first surface of the list). False: not drawn.
  bool SetupWaterDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it);
  //! The waves of foam on the beach drawn at a time.
  static constexpr int BEACH_WAVES = 3;
  //! The beach (eDC_WaterBeach): pass nPass, a wave of foam (0 to BEACH_WAVES - 1) or the wet sand
  //! under them (BEACH_WAVES); bFaint: TerrainWaterBeachResearch's (SShaderProps::bBeachFaint). False: not drawn.
  bool SetupBeachDraw(SPipelineKey &Key, SDrawConstants &dc, int nPass, bool bFaint);
  //! The sea floor under the ocean (eDC_WaterBottom) with the element's texture pTex (may be NULL).
  void SetupWaterBottomDraw(SPipelineKey &Key, SDrawConstants &dc, CTexture *pTex);
  //! Copies the main view's target and its depth buffer as drawn so far (m_bSceneCopied); with pRect
  //! (left, top, right, bottom in its pixels) only that part of the target, which leaves the copies
  //! incomplete (not m_bSceneCopied).
  bool CopySceneForWater(const int *pRect = nullptr);
  void ReleaseWaterResources();
  //! Starts making the pixels of the wave and caustics textures on a thread of their own (at
  //! start-up; GetWaveTexture and GetCausticsTexture wait for it).
  void StartWaterTextures();
  //! Waits for that thread (Release: before the DLL can go).
  void EndWaterTextures();
  //! The texture index of the wave slopes the water program samples (made on first use).
  int GetWaveTexture();
  //! The caustics on the terrain under the ocean (eDC_Caustics). False: not drawn.
  bool SetupCausticsDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it);
  //! The texture index of the caustics pattern (made on first use), -1 without one.
  int GetCausticsTexture();
  //! The texture index of the foam's pattern (MakeFoamTexture; made on first use), -1 without one.
  int GetFoamTexture();
  //! The texture array of the ponds' ripple (PondRipple.h: the original's terrain water's frames; made on first use), -1
  //! without one.
  int GetPondRippleTexture();
  //! The glass of a scope (eDC_ScopeLens, WorldViewProj its transform). False: not drawn.
  bool SetupScopeLensDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it, const Matrix44 &WorldViewProj);
  //! The part of the main view's target (left, top, right, bottom in its pixels) that the glass of a
  //! scope shows (ScopeLens, General.hlsl); false when its vertices are not all in front of the camera.
  bool ScopeLensRect(const SRenderItem &it, const Matrix44 &WorldViewProj, int Rect[4]) const;
  //! An element's vertices on the screen (least x, y, greatest x, y; -1 to 1); none when one is not in front of the camera.
  //! pWorldZ: the first one's height, also then.
  static std::optional<std::array<float, 4>> ScreenBounds(const SRenderItem &it, const Matrix44 &WorldViewProj, float *pWorldZ = nullptr);
  //! Before a water volume is drawn: the scene's copy again where a water drawn before it shows through it.
  void CopyWaterUnderVolume(const SRenderItem &it, const Matrix44 &WorldViewProj);
  //! Before the main view is drawn (Items: its render items): with r_WaterReflections and an
  //! ocean surface among the items, the scene mirrored in the water plane into m_pReflectionColor,
  //! when the last one is out of date (r_WaterUpdate*): the 3D engine renders it with
  //! DrawLowDetail (d3d12_WaterReflectionFlags: the sky, the terrain, the static objects, the far
  //! sprites), seen by the camera mirrored in the water plane; then its mip levels.
  void UpdateWaterReflection(std::span<const SRenderItem> Items);
  void ReleaseWaterReflection();
  //! The reflection pass's projection: its near plane replaced by the water plane, so that nothing
  //! under the water is drawn into the reflection.
  void ClipProjectionToWater(Matrix44 &Proj, const Matrix44 &View) const;
  //! Proj's near plane replaced by the plane through vPoint with the normal vNormal (world space; View
  //! the world to view), its side the normal points to kept; the camera must be on the other side.
  static void ClipProjectionToPlane(Matrix44 &Proj, const Matrix44 &View, const Vec3 &vNormal, const Vec3 &vPoint);

  //////////////////////////////////////////////////////////////////////////
  // Mirrors.cpp: the mirrors (TemplGlassEnvTex, eDC_Mirror), the copy of the screen over a model
  // (TemplRefrEnvTex, eDC_ScreenTex) and the heat haze particles (eDC_HeatHaze)

  //! Before the main view is drawn (Items: its render items): the scene mirrored in the plane of the
  //! nearest mirror among the items, seen by the camera mirrored in it, into m_pMirrorColor: the 3D
  //! engine renders it with DrawLowDetail (the template's scene: the sky, the terrain, the static
  //! objects, the entities, the particles, the far sprites), the near plane the mirror's plane.
  void UpdateMirror(std::span<const SRenderItem> Items);
  void ReleaseMirror();
  //! A mirror (eDC_Mirror): the frame's mirror picture (UpdateMirror) at the pixel seen by the
  //! mirrored camera, * "ReflectAmount" + the texture * (1 - it), alpha "Opacity" * the texture's;
  //! another mirror of the frame has no picture (the texture's part alone, as the original's without
  //! its target). False: not drawn.
  bool SetupMirrorDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it, CTexture *pTex);
  //! TemplRefrEnvTex (eDC_ScreenTex): the copy of the scene drawn so far (CopySceneForWater) as its
  //! texture, unlit. False: not drawn.
  bool SetupScreenTexDraw(SPipelineKey &Key, SDrawConstants &dc);
  //! TemplBumpOffsetEnv (eDC_ScreenBump): the copy of the scene drawn so far at the pixel moved by the
  //! normal map's xy * "BumpAmountX/Y", + the texture (pTex, or none), opaque. False: not drawn.
  bool SetupScreenBumpDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it, CTexture *pTex);
  //! Heat haze particles (a run of sprites of a heat haze shader): their mask (haze_mask) times their
  //! alpha over the copy of the scene seen through a ripple (WaterBump); r_HeatHaze 1. False: not drawn.
  bool SetupHeatHazeDraw(SPipelineKey &Key, SDrawConstants &dc);
  //! r_HeatHaze (looked up on first use).
  bool IsHeatHazeOn();

  // TemplateFx.cpp: the templates of shaders of their own (eDC_ShaderFx, eDC_ShaderFxBlend)
  //! The draw of a template of a shader of its own (Props.eFx): its textures, constants and blend, the
  //! fur's model itself (its shells: SetupFurShell). pTex: the material's texture, or none. False: not drawn.
  bool SetupTemplateFxDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it, const SShaderProps &Props, CTexture *pTex);
  //! The fur's shell n (1 to FUR_SHELLS) over the model drawn by SetupTemplateFxDraw: n cm out, blended.
  static void SetupFurShell(SPipelineKey &Key, SDrawConstants &dc, int n);
  static constexpr int FUR_SHELLS = 8;
  //! A texture of the game the templates name (Defaults/colors2, ...), loaded once (FT_CLAMP: clamped).
  CTexture *GetFxTexture(int nIndex, const char *szName, int nFlags);

  CD3D12Resource m_pMirrorColor, m_pMirrorDepth;
  D3D12_CPU_DESCRIPTOR_HANDLE m_hMirrorRTV = {}, m_hMirrorDSV = {};
  int m_nMirrorSRV = -1;
  int m_nMirrorWidth = 0, m_nMirrorHeight = 0;
  bool m_bMirrorPass = false;               //!< the mirror's scene is being rendered (m_bReflectionPass too)
  const CCObject *m_pMirrorObj = nullptr;   //!< the object whose mirror the picture is, this frame (m_nMirrorFrame)
  const CRendElement *m_pMirrorRE = nullptr;
  int m_nMirrorFrame = -1;
  Vec3 m_vMirrorNormal, m_vMirrorPoint;     //!< its plane (the normal towards the camera)
  Matrix44 m_MirrorViewProj;                //!< world to clip of the mirrored camera (without the clip)
  CTexture *m_pHazeMask = nullptr;          //!< textures/haze_mask (one reference)
  CTexture *m_pHazeBump = nullptr;          //!< textures/waterbump (one reference)
  ICVar *m_pHeatHaze = nullptr;             //!< r_HeatHaze
  CTexture *m_pFxTextures[8] = {};          //!< GetFxTexture's (one reference each)

  //! The levels of a copy's depth tiles (BuildDepthTiles).
  static constexpr int DEPTH_TILE_LEVELS = 7;
  //! A copy of the main view's target and of its depth buffer (CopySceneForWater).
  struct SSceneCopy
  {
    CD3D12Resource pColor, pDepth;
    int nColorSRV = -1, nDepthSRV = -1;
    int nWidth = 0, nHeight = 0;
    DXGI_FORMAT ColorFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;    //!< how the depth copy is read (CD3D12Device::GetMainDepthSRVFormat)
    //! The depth tiles of the depth copy (R32_FLOAT, DEPTH_TILE_LEVELS mip levels, its SRV of all of
    //! them; made on first use) and the descriptor tables of their two kernels.
    CD3D12Texture *pTiles = nullptr;
    int nTileTables = -1;
    int nTileWidth = 0, nTileHeight = 0;    //!< level 0's size
  };
  void FreeSceneCopy(SSceneCopy &Copy);
  //! The textures of a copy of the main view's target and its depth (Copy's, made again for a new size or format) and their
  //! SRVs; false: none.
  bool EnsureSceneCopy(SSceneCopy &Copy);
  //! The depth tiles of the copy made last (whole, not m_bSceneCopied's rectangle): level 0 the least
  //! depth of each XR_DEPTH_TILE x XR_DEPTH_TILE pixels of the depth copy, each next level the least
  //! of 2 x 2 texels of the one before, made in the copy's pTiles by two compute kernels
  //! (DepthTiles.hlsl); m_nSceneTileSRV. The march of the ocean's reflection through the copies goes
  //! past the steps they show cannot meet the scene (Water.hlsl). False: none (no copy, or the
  //! tiles could not be made).
  bool BuildDepthTiles();
  void FreeDepthTiles(SSceneCopy &Copy);
  //! [0] of the back buffer (the screen effects), [1] of the HDR target or an upscaler's scene (the
  //! water, in the scene): apart, so that a frame with both does not make them again.
  SSceneCopy m_SceneCopies[2];
  SSceneCopy *m_pSceneCopy = nullptr;       //!< the copy made last, whole
  int m_nSceneColorSRV = -1, m_nSceneDepthSRV = -1;   //!< the texture table indices of the copy made last
  int m_nSceneTileSRV = -1;                 //!< the depth tiles of m_pSceneCopy, -1 until built for it
  bool m_bSceneCopied = false;              //!< the copies hold the current list's scene
  struct SWaterRect
  {
    RECT Rect;
    float fZ;
  };
  std::vector<SWaterRect> m_WaterRects;     //!< the water volumes the current list has drawn, on the screen
  bool m_bSceneCopyOld = false;             //!< the list's copy is from before its water: the heat haze renews its colour
  CTexture *m_pBeachTexture = nullptr;      //!< textures/wave1 (one reference)
  CTexture *m_pBeachWetTexture = nullptr;   //!< textures/water2 (one reference)
  CTexture *m_pBeachBumpTexture = nullptr;  //!< textures/fire_noise as a normal map (one reference)
  CTexture *m_pBeachFaintTexture = nullptr; //!< textures/wave2: TerrainWaterBeachResearch's waves (one reference)
  CTexture *m_pBeachDetailTexture = nullptr; //!< textures/water1: its third layer (one reference)
  int m_nWaveTexture = 0;                   //!< GetWaveTexture: its ID, 0 not made yet, -1 failed
  int m_nPondRippleTexture = 0;             //!< GetPondRippleTexture: its ID, 0 not made yet, -1 failed
  int m_nCausticsTexture = 0;               //!< GetCausticsTexture: its ID, 0 not made yet, -1 failed
  int m_nFoamTexture = 0;                   //!< GetFoamTexture: its ID, 0 not made yet, -1 failed
  float m_fCausticsMinMean = 1;             //!< the mean of the smaller of two texels of it (its mean 1)
  static constexpr int REFLECTION_MIPS = 8;  //!< the most mip levels of m_pReflectionColor
  CD3D12Resource m_pReflectionColor, m_pReflectionDepth;
  D3D12_CPU_DESCRIPTOR_HANDLE m_hReflectionRTV = {}, m_hReflectionDSV = {};
  D3D12_CPU_DESCRIPTOR_HANDLE m_hReflectionMipRTV[REFLECTION_MIPS - 1] = {};   //!< the RTVs of levels 1 on
  int m_nReflectionMipSRV[REFLECTION_MIPS - 1] = { -1, -1, -1, -1, -1, -1, -1 }; //!< the SRVs of levels 0, 1, ... alone (the next is made from each)
  int m_nReflectionSRV = -1;                //!< all its levels
  int m_nReflectionMips = 0;
  int m_nReflectionWidth = 0, m_nReflectionHeight = 0;
  bool m_bReflectionPass = false;           //!< the reflection's scene is being rendered
  bool m_bReflectionValid = false;          //!< m_pReflectionColor holds a reflection for this frame's ocean
  float m_fReflectionWaterZ = 0;            //!< the water level it mirrors
  float m_fReflectionTime = 0;              //!< ITimer time it was drawn at
  float m_fReflectionFov = 0;               //!< the camera's field of view then
  Vec3 m_vReflectionCamPos, m_vReflectionCamDir;  //!< the frame's camera it was drawn for
  Matrix44 m_ReflectionViewProj;            //!< world to clip of the mirrored camera (without the water clip)

  //////////////////////////////////////////////////////////////////////////
  // OceanFFT.cpp: the FFT ocean's waves (d3d12_WaterFFT)

  //! Once a frame before the main view's scenes when its list (Items) has water: the sea's waves at
  //! the frame's time into m_Ocean.pWaves (the targets made on the first call, the sea when
  //! d3d12_WaterWind changes). d3d12_WaterFFT 0: released.
  void UpdateOcean(std::span<const SRenderItem> Items);
  bool EnsureOceanTargets();
  //! The sea of the wind fWind (m / s) on the CPU, its h0 uploaded.
  bool MakeOcean(float fWind);
  //! The water's constants of the FFT waves (SetupWaterDraw; fBump the bump amounts' slope factor;
  //! nFoamPattern the foam's pattern's texture index, -1: no foam): false without them (the static
  //! wave texture then).
  bool SetOceanConstants(SDrawConstants &dc, float fBump, int nFoamPattern) const;
  //! The share of the surf's foam shown under the scene's sun (m_SunColor): d3d12_WaterSurfNight under a moon, all by
  //! day and without a sun (OceanSpectrum::SurfLightShare).
  float SurfLightShare() const;
  //! The caustics' constants of the FFT ocean for the sea floor's draw (SetupCausticsDraw: d3d12_WaterCaustics; fSun
  //! their strength by the sun's height): false without them (the static caustics texture then).
  bool SetOceanCaustics(SDrawConstants &dc, float fSun) const;
  void ReleaseOcean();
  struct SOceanState
  {
    CD3D12Texture *pH0 = nullptr;           //!< h0 of the sea (RGBA32F, a slice a cascade: re, im, the steps of its Omega)
    CD3D12Texture *pRows = nullptr;         //!< the spectra transformed along x (RGBA32F, two slices a cascade)
    CD3D12Texture *pFields = nullptr;       //!< and along y: the fields
    CD3D12Texture *pWaves = nullptr;        //!< the waves (RGBA16F, a slice a cascade, XR_OCEAN_MIPS levels; its SRV the water's)
    CD3D12Texture *pLevel4 = nullptr;       //!< their level 4 for the last kernel
    CD3D12Texture *pFoam[2] = {};           //!< the foam's state (d3d12_WaterFoam; RGBA32F, a slice a cascade: the
                                            //!< whitecaps, the displacement, the height), the frame's and the one
                                            //!< before's taking turns (nFoam the frame's)
    CD3D12Texture *pFoamView = nullptr;     //!< the last state's view (RGBA16F, XR_OCEAN_MIPS levels; its SRV the water's)
    CD3D12Texture *pFoamLevel4 = nullptr;   //!< its level 4 for the last kernel
    CD3D12Texture *pCaustics = nullptr;     //!< the caustics (d3d12_WaterCaustics; RGBA16F, a slice a caustics cascade: the
                                            //!< light at its four depths; XR_CAUSTICS_MIPS levels; its SRV the sea floor's)
    int nCausticsFrame = -1;                //!< the frame that made them, -1 none yet
    int nFoam = 0;                          //!< the target of pFoam the last frame made
    int nFoamFrame = -1;                    //!< that frame, -1 none yet
    double fFoamTime = 0;                   //!< its time (s)
    int nTables = -1;                       //!< the kernels' descriptor tables
    int nFrame = -1;                        //!< the frame the waves were made in, -1 none yet
    int nCheckFrame = -1;                   //!< the last frame UpdateOcean ran in
    SOceanSight Sight;                      //!< d3d12_WaterSkipUnseen
    int nQueries[D3D12_FRAMES] = { -1, -1 };  //!< by frame slot: the occlusion query of its grid's depth pass (-1: none)
    int nQueryFrame = -1;                   //!< the last frame with such a pass
    bool bFailed = false;                   //!< no targets (until d3d12_WaterFFT 0)
    float fWind = 0;                        //!< the wind of the sea in pH0
    float fSlopeRMS = 0;                    //!< its slopes' RMS along an axis
    float fSlopeRMS0 = 0;                   //!< the long cascade's (unscaled)
    float fFineVar = 0;                     //!< the variance of its ripple finer than the short cascade (both axes, unscaled)
    float fHeightWeight[XR_OCEAN_CASCADES] = {};  //!< each cascade's height's weight (SSea::HeightWeight)
    float fDivRMS[XR_OCEAN_CASCADES] = {};  //!< the RMS of each cascade's displacement's divergence (SSea::JacobianSigma at 1)
    float fWhitecapZ[XR_OCEAN_CASCADES] = {};  //!< the normal quantile of each cascade's share of the whitecaps breaking (0: none)
    float fWhitecapOnset = -1;              //!< the d3d12_WaterWhitecapWind fWhitecapZ is of (-1: to make, UpdateOcean)
    float fHeightRMS0 = 0;                  //!< the RMS of the long cascade's height (m, unscaled)
    float fHs = 0;                          //!< the sea's significant height (m, unscaled)
    float fPeakSpeed = 0;                   //!< the speed of the waves at the spectrum's peak (m / s)
  };
  SOceanState m_Ocean;

  //////////////////////////////////////////////////////////////////////////
  // Wake.cpp: the wakes of the bodies moving through the ocean (d3d12_WaterWakes)

  //! Once a frame before the main view's scenes when its list (Items) has the ocean: the bodies
  //! crossing its surface, the steps of the waves in the window around the camera over the frame's
  //! time, their view (the targets made on the first call). d3d12_WaterWakes 0: released.
  void UpdateWakes(std::span<const SRenderItem> Items);
  bool EnsureWakeTargets();
  //! The bodies of the frame that moved since the last step (m_Wakes.Seen the frame's; dt the time since it).
  void GatherWakeBodies(std::vector<WakeBodies::SStepBody> &Bodies, float dt);
  //! The bodies crossing the ocean's surface over water within WAKE_HALF_WINDOW of the camera, by entity (false: no
  //! engine to ask).
  bool GatherWaterBodies(std::vector<std::pair<int, WakeBodies::SBody>> &Now) const;
  //! The water's constants of the wakes (SetupWaterDraw: vLightPos[0..1]; bFoam their foam): false (and none) without them.
  bool SetWakeConstants(SDrawConstants &dc, bool bFoam) const;
  void ReleaseWakes();
  struct SWakeState
  {
    CD3D12Texture *pState = nullptr;        //!< the window (RG32F: Shaders/Wake.hlsli's q)
    CD3D12Texture *pRows = nullptr;         //!< its spectrum along x (RG32F)
    CD3D12Texture *pColumns = nullptr;      //!< and along y, turned over the step and transformed back (RG32F)
    CD3D12Texture *pFoam[2] = {};           //!< the foam (R32F), the frame's and the one before's taking turns (nFoam the frame's)
    CD3D12Texture *pView = nullptr;         //!< the view (RGBA16F, XR_WAKE_MIPS levels: the slopes, their square, the foam; its SRV the water's)
    CD3D12Texture *pHeights = nullptr;      //!< the heights for the ocean's grid (R16F, XR_WAKE_MIPS levels; its SRV the water's vertex program's)
    int nHeightsFrame = -1;                 //!< the frame they were last made (with d3d12_WaterGeometry), -1 none since the last clear
    int nFoam = 0;
    int nTables = -1;                       //!< the kernels' descriptor tables
    int nFrame = -1;                        //!< the frame of the last step, -1 none yet
    double fTime = 0;                       //!< its time (s)
    int nCell[2] = {};                      //!< the cell of the window's centre then
    double fStirred = 0;                    //!< the time (s) something last stirred the window (WakeBodies.h's Stirred)
    bool bCalm = false;                     //!< nothing for WAKE_QUIET s: no steps, the water without wakes
    float fShare = 1;                       //!< the share of the wakes the water shows (CalmShare)
    bool bFailed = false;                   //!< no targets (until d3d12_WaterWakes 0)
    std::vector<std::pair<int, WakeBodies::SBody>> Seen;  //!< the bodies crossing the surface at the last step, by entity
    std::vector<WakeBodies::SStepBody> Bodies;            //!< the frame's that make waves
  };
  SWakeState m_Wakes;

  //////////////////////////////////////////////////////////////////////////
  // OceanGrid.cpp: the ocean's grid in place of the game's disc (d3d12_WaterGeometry)

  //! The ocean's grid in place of the game's disc of the ocean (DrawLeafItem, after SetupWaterDraw): its constants in dc
  //! (vLightSpec, the bodies in vLightColor and vLightAtten) and its transform; empty (the disc drawn as it is) where it
  //! does not apply (d3d12_WaterGeometry 0, no FFT ocean, an environment cube, a water volume, a disc not as the game's).
  std::optional<SGeomDraw> SetupOceanGrid(SDrawConstants &dc, const SRenderItem &it, CLeafBuffer *pLB);
  bool EnsureOceanGrid();
  //! The terrain's heights for the grid's depth under the level and the open sea's share by them at the water level
  //! fLevel (WaterBodies.h; made for each level).
  bool EnsureGridTerrain(float fLevel);
  //! The grid (Geom, SetupOceanGrid's) of the water's draw: with d3d12_WaterDeferred its depth alone, then the water
  //! program over the view where it is in front of the scene's copy (Water.hlsl's PSDeferred), each pixel shaded once;
  //! else (MSAA, its debug views 29 and 30, no view of the depth buffer) the grid shaded as it is drawn.
  void DrawOceanGrid(const SPipelineKey &Key, const SDrawConstants &dc, const SGeomDraw &Geom);
  void ReleaseOceanGrid();
  struct SOceanGridState
  {
    CD3D12Buffer *pVB = nullptr;            //!< OceanGrid::Build's vertices (VERTEX_FORMAT_P3F_COL4UB), then the 3 of a triangle over the view
    CD3D12Buffer *pIB = nullptr;            //!< and its triangles (R32_UINT), then that triangle's
    uint32 nVertices = 0, nIndices = 0;     //!< the grid's
    ComPtr<ID3D12Resource> pDepth;          //!< the depth buffer nDepthSRV is of (kept: a new one is never at its address)
    DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
    int nDepthSRV = -1;                     //!< the main view's depth buffer in the texture table (PSDeferred)
    std::vector<float> Rings;               //!< the frame's rings' radii (OceanGrid::FrameRings)
    CD3D12Texture *pTerrain = nullptr;      //!< the terrain's heights and the open sea's share there (R32G32F: WaterBodies.h; a texel a unit of its height map, the texel i at i units)
    float fTerrainScale = 0, fTerrainOffset = 0;  //!< the world (m) to its uv: x * scale + offset
    float fTerrainLevel = 0;                //!< the water level the share was found for
    int nPonds = 0, nPondHeights = 0, nSeaHeights = 0, nLargestPond = 0, nTerrainUnit = 0;  //!< WaterBodies::OpenShare's, the heights' spacing (m; the frame dump)
    bool bTerrainStale = true;              //!< a level loaded since it was made (PreLoad)
    bool bFailed = false;                   //!< no grid (until d3d12_WaterGeometry 0)
    int nBodiesFrame = -1;                  //!< the frame of Bodies
    std::vector<std::pair<int, WakeBodies::SBody>> Bodies;  //!< the bodies in the water without the wakes (theirs with them)
  };
  SOceanGridState m_OceanGrid;

  //////////////////////////////////////////////////////////////////////////
  // DrawDistance.cpp: the levels' view distances made farther (r_DrawDistance, DrawDistance.h)

  //! Once a frame (BeginFrame): with r_DrawDistance, the engine's variables of the level's distances set (the terrain's
  //! full detail and the vegetation's sprites farther on the levels of DrawDistance::LEVELS; in the game's dev mode the
  //! objects' view distance and the characters' detail on every level), the game's own values given back without.
  void UpdateDrawDistance();
  //! Every variable it holds given back its own value (Release).
  void ReleaseDrawDistance();
  static constexpr int DRAW_DISTANCE_VARS = 4;
  struct SDrawDistanceVar
  {
    ICVar *pVar = nullptr;                  //!< looked up on first use (ca_LodBias: once CryAnimation has it)
    DrawDistance::CHeldValue Held;          //!< its value and the game's own
    bool bDumpCleared = false;              //!< its VF_DUMPTODISK taken off while held (the game saves none of ours)
  };
  SDrawDistanceVar m_DrawDistanceVars[DRAW_DISTANCE_VARS];  //!< e_terrain_lod_ratio, e_vegetation_sprites_distance_ratio, e_obj_view_dist_ratio, ca_LodBias
  std::string m_DrawDistanceLevel;          //!< the level of the last frame (its folder's name)

  //////////////////////////////////////////////////////////////////////////
  // Underwater.cpp: the view from under the ocean's surface (d3d12_WaterUnder)

  //! Once a frame before the main view's scenes: m_bUnderwater, the camera under the ocean's surface with the ocean in its
  //! list (Items) and the light in its water on (d3d12_WaterVolume): the main view's lists then leave out the ocean's fog
  //! volume's fog passes, the ocean from below gives its surface's light alone, and the blended list draws the light in the
  //! water over the scene after the water surfaces (DrawUnderwater); the caustics made for it. Else m_bUnderLine
  //! (d3d12_WaterUnderLine): the camera over the level but its near plane under it (UnderwaterLight.h's NearPlaneDrop).
  void UpdateUnderwater(std::span<const SRenderItem> Items);
  //! m_bUnderwater in the main view's lists (not in the scenes it shows: the reflection, the cubes, the shadow maps).
  bool UnderwaterOn() const;
  //! DrawUnderwater's pass in the main view's blended list: m_bUnderwater or m_bUnderLine, in the lists of UnderwaterOn.
  bool UnderPassOn() const;
  //! The blended list's pass after the water surfaces (UnderwaterOn): the scene as drawn so far copied (m_UnderCopy; the
  //! copy of the list's start stays the flares'), with d3d12_WaterUnderShare the sun's light at one point of each pixel's
  //! ray into m_pUnderTaps (Underwater.hlsl's PSTaps), then a triangle over the view of Underwater.hlsl; m_bUnderDrawn.
  void DrawUnderwater();
  //! m_pUnderTaps of the main view's target's size (R32_FLOAT, a render target); false without it.
  bool EnsureUnderTaps();
  //! A draw of the blended list after DrawUnderwater (m_bUnderDrawn) with the blend nState: the light in the water over its
  //! colour (SDrawConstants::vUnder); none for a blend that multiplies the frame.
  void SetUnderwaterFog(SDrawConstants &dc, uint32 nState) const;
  //! How far over the level the ocean's surface may be (the grid's crests), for the view's path through the water.
  float UnderCap() const;
  //! d3d12_WaterUnderClear: the light the water of the fog volume FV scatters a metre at the surface from this frame's sun
  //! and sky (UnderwaterLight.h's ClearSource; rgb, w 1), for the view's pass and the surface seen from below.
  void UnderClearSource(const SFogVolume &FV, float vSource[4]) const;
  //! d3d12_WaterUnderAdapt and d3d12_WaterUnderExposure with the main view under the water (m_bUnderwater): the eye's white
  //! balance and exposure at the camera's depth m_fUnderDepth, each channel's factor of the HDR resolve (UnderwaterLight.h's
  //! Balance times UnderExposure; rgb, w 1); false without.
  bool UnderBalance(float vGain[4]) const;
  void ReleaseUnderwater();
  bool m_bUnderwater = false;
  //! d3d12_WaterUnderLine: the camera over the ocean's level, its near plane under it: the pass for the pixels whose ray
  //! goes under the level before the near plane (the surface clipped there), from where it does (Underwater.hlsli's
  //! UnderLineStart); the rest of the view as above the water.
  bool m_bUnderLine = false;
  float m_fUnderDepth = 0;        //!< with m_bUnderwater the camera's depth under the ocean's level (m)
  bool m_bUnderDrawn = false;     //!< the blended list being drawn has drawn the light in the water (DrawItems resets it)
  SSceneCopy m_UnderCopy;
  //! d3d12_RTPbrScreen: the main view's picture and depth at the end of a frame with reflections by rays of the RayMaster
  //! maps (m_nPbrReflFrame; once a frame, before the engine first clears the depth for what it draws near, else at the
  //! scene's end), for the next frame's (General.hlsl's PrevFrameAt: the light of what a ray hits where this
  //! frame saw it, its lamps, its fog and all, in place of RayShade's light maps and sun); its world to clip, jitter and
  //! projection, its size, and the frame (m_nFrames) it was made in.
  void CopySceneForReflections();
  bool WantsSceneCopyForReflections() const;   //!< a frame with such reflections whose picture is not copied yet
  SSceneCopy m_ReflCopy;
  Matrix44 m_ReflCopyViewProj;
  float m_ReflCopyParams[4] = { 0, 0, 0, 0 };
  int m_ReflCopySize[2] = { 0, 0 };
  int m_nReflCopyFrame = -2;
  int m_nPbrReflFrame = -2;       //!< the last frame (m_nFrames) a draw reflected by rays with the RayMaster maps (nPbr.z)
  //! The first such draw of a frame in the main view (Draw.cpp's surfaces with rays): m_nPbrReflFrame and its view (world to
  //! clip, jitter, projection, size; m_ReflCopy's).
  void NotePbrReflView();
  Matrix44 m_PbrReflViewProj;
  float m_PbrReflParams[4] = { 0, 0, 0, 0 };
  int m_PbrReflSize[2] = { 0, 0 };
  CD3D12Texture *m_pUnderTaps = nullptr;  //!< d3d12_WaterUnderShare: each pixel's sun at one segment of its ray (Underwater.hlsl's PSTaps)

  //////////////////////////////////////////////////////////////////////////
  // EnvCubes.cpp: the cubes of the scene around the objects of TemplReflEnvCM (EEnvMap::Auto)

  //! A cube of the scene seen from a point.
  struct SEnvCube
  {
    CD3D12Resource pColor, pDepth;
    D3D12_CPU_DESCRIPTOR_HANDLE hRTV[6] = {}, hDSV = {};
    int nSRV = -1;                          //!< the texture table index (a TEXTURECUBE view)
    int nSize = 0;
    DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN; //!< of the faces: D3D12_BACKBUFFER_FORMAT, or D3D12_HDR_FORMAT with r_HDRRendering
    Vec3 vPos = Vec3(0, 0, 0);              //!< where it is seen from
    int nFaces = 0;                         //!< faces drawn since it was made (6: all)
    int nNextFace = 0;                      //!< the face redrawn next
    float fFaceTime = 0;                    //!< ITimer time of the last face drawn
    int nUsedFrame = -1;                    //!< m_nFrames of the last frame an object used it
    float fUsedTime = 0;                    //!< ITimer time of that frame
  };
  //! Before the main view is drawn (Items: its render items): the cubes of its objects with an auto
  //! cube map, their faces redrawn as r_EnvCMupdateInterval says.
  void UpdateEnvCubes(std::span<const SRenderItem> Items);
  //! Face nFace of a cube: the 3D engine renders the scene (DrawLowDetail) from the cube's point.
  void DrawEnvCubeFace(SEnvCube &Cube, int nFace);
  //! The texture table index of the cube of an item with an auto cube map, -1 without one.
  int GetEnvCubeSRV(const SRenderItem &it) const;
  void FreeEnvCube(SEnvCube &Cube);
  void ReleaseEnvCubes();

  std::vector<SEnvCube> m_EnvCubes;
  bool m_bEnvCubePass = false;              //!< a face of a cube is being rendered

  //////////////////////////////////////////////////////////////////////////
  // FarSprites.cpp: the far vegetation sprites (MakeSprite, DrawObjSprites)

  //! Before the main view is drawn: the pictures of the objects MakeSprite got since the last time.
  void BakeSprites();
  //! Draws the pictures of one object (24 directions) into the off screen target, from tile nFirstTile on.
  void BakeSpriteObject(IStatObj *pObj, int nFirstTile, int nTilesPerRow, int nTileSize);
  //! Forgets the objects whose sprite IDs the engine has all removed, with their arrays.
  void PurgeSprites();
  void ReleaseSprites();

  static constexpr int SPRITE_ANGLES = 24;  //!< MakeSprite's angles: 90 to 435 degrees in steps of 15
  //! The sprites of one object (the one MakeSprite got).
  struct SSpriteSet
  {
    int nID[SPRITE_ANGLES] = {};            //!< MakeSprite's texture IDs (no GPU texture), 0 where it was not called
    CTexture *pTex[SPRITE_ANGLES] = {};     //!< the textures of the IDs (for a check: the engine may remove them)
    int nArrayID = 0;                       //!< the pictures: a texture array of 24 slices (one reference)
    CTexture *pArray = nullptr;
    bool bBaked = false;                    //!< the array holds the pictures
    Vec3 vBoxMin, vBoxMax;                  //!< the object's box when baked
    float fRadius = 0;                      //!< the largest horizontal distance of a box corner from the object's z axis
  };
  std::unordered_map<IStatObj *, SSpriteSet> m_Sprites;
  std::vector<IStatObj *> m_SpritesToBake;  //!< MakeSprite got them, not baked yet
  bool m_bSpritePass = false;               //!< a sprite's picture is being drawn
  struct SSpriteQuad
  {
    int nSRV;                               //!< the texture array's table index
    struct_VERTEX_FORMAT_P3F_COL4UB_TEX2F v[4];   //!< top left, top right, bottom left, bottom right
  };
  std::vector<SSpriteQuad> m_SpriteQuads;   //!< DrawObjSprites' quads of the call

  //////////////////////////////////////////////////////////////////////////
  // Shadows.cpp: the shadow maps of the static objects

  //! A shadow map of a frustum of the engine (MakeShadowMapFrustum).
  struct SShadowMap
  {
    const void *pFrustum = nullptr;         //!< the frustum it was drawn for
    CD3D12Resource pDepth;
    D3D12_CPU_DESCRIPTOR_HANDLE hDSV = {};
    int nSRV = -1;                          //!< the texture table index
    int nSize = 0;
    float fRadius = 0;                      //!< the radius of its circle in the caster's space
    Matrix44 LocalToMap;                    //!< the caster's space to the map: x, y -1..1 across the circle, z 0..1 away from the sun
    bool bEntities = false;                 //!< an entity's map: drawn in every frame its caster is seen
    int nLastUsedFrame = 0;                 //!< m_nFrames
    int nDrawnFrame = 0;
  };
  //! EF_AddEf: the casters whose shadows fall on an object (CCObject::m_pShadowCasters), for
  //! UpdateShadowMaps.
  void NoteShadowCasters(const CCObject *pObj);
  //! Before the main view is drawn: the maps of the frustums of the casters noted since the last
  //! time, where they have none.
  void UpdateShadowMaps();
  //! The map of a frustum whose caster instance is at vOrigin (an entity's map is drawn there).
  bool DrawShadowMap(void *pFrustum, const Vec3 &vOrigin);
  //! Adds to the scene being started what a frustum shows: its static objects at a caster instance
  //! at *pPos scaled by fScale (pPos nullptr: in the caster's space, for the frustum's own map), or
  //! its entities as they are. The number of objects and entities added.
  int AddFrustumCasters(const void *pFrustum, const Vec3 *pPos, float fScale);
  //! The same for every frustum of the casters noted in the frame (m_FrameCasterLists), once each.
  int AddLiveCasters();
  //! In a shadow map pass: the key and constants of a caster's part (its depth, the alpha test
  //! with its texture's alpha). False: not drawn (blended and other parts).
  bool SetupShadowCasterDraw(SPipelineKey &Key, SDrawConstants &dc, const SRenderItem &it);
  //! The maps of the casters of pObj into dc (DF_SHADOWS). False: none is drawn.
  bool SetupShadowReceiver(SDrawConstants &dc, const CCObject *pObj);
  //! The map of a frustum, nullptr when it has none.
  SShadowMap *FindShadowMap(const void *pFrustum);
  //! The same when the map holds what the frustum shows now (nullptr: it has to be drawn).
  SShadowMap *FindDrawnShadowMap(const void *pFrustum);
  int ShadowMapSize(const void *pFrustum) const;
  void FreeShadowMaps();
  void FreeShadowMap(SShadowMap &Map);
  //! A map no longer used goes to m_SpareShadowMaps (the oldest spare is freed past the limit).
  void SpareShadowMap(SShadowMap &Map);
  void ReleaseShadowMaps();
  //! d3d12_ShadowDebug: the maps of the frame over the main view.
  void DrawShadowMapDebug();

  std::unordered_map<int, SShadowMap> m_ShadowMaps;   //!< by the ID written into the frustum
  //! Maps no longer used, with their depth texture and views, for the next map of their size: an
  //! entity's map goes when its caster is out of view for a frame and comes back with it, and a
  //! new depth texture costs the kernel as much as a frame.
  std::vector<SShadowMap> m_SpareShadowMaps;
  std::vector<const void *> m_ShadowCasterLists;      //!< NoteShadowCasters: the list2<ShadowMapLightSourceInstance> of the frame
  std::vector<const void *> m_FrameCasterLists;       //!< the same, taken by UpdateShadowMaps for the rest of the frame
  //! MakeShadowMapFrustum: the leaf buffers of the static objects the engine makes shadow maps for (the vegetation that
  //! casts), of each of their levels of detail (IsStaticCaster, d3d12_StaticCasters).
  std::unordered_set<const void *> m_StaticCasterBuffers;
  //! Whether an item is a part of one of those (its leaf buffer one of m_StaticCasterBuffers).
  bool IsStaticCaster(const SRenderItem &it) const;
  int m_nNextShadowMapID = 0x40000000;                //!< the maps' IDs, apart from the texture IDs
  bool m_bShadowMapPass = false;                      //!< a shadow map is being drawn

  //////////////////////////////////////////////////////////////////////////
  // Cascades.cpp: the sun's cascaded shadow maps (d3d12_ShadowCascades)

  //! One cascade of the frame.
  struct SCascade
  {
    Matrix44 WorldToMap;      //!< world to its slice: x, y -1..1 across it, z 0..1 away from the sun
    float fEnd = 0;           //!< the view depth where it ends
    float fCenter[2] = {};    //!< the middle of its square along the sun's x and y axes
    float fHalfSize = 0;      //!< half the width of its square (m)
    float fTexel = 0;         //!< the width of a texel (m)
    float fZMin = 0, fZMax = 0; //!< its range along the sun's z axis (towards the sun): depth 1 at fZMin, 0 at fZMax
    //! Where its receivers are seen from the sun: the edges of the outline (the sun's x, y) of the
    //! view's points that take their shadow from it, each its outward normal and its distance along
    //! it; and how far around it the receivers read the slice (m).
    float Edges[8][3] = {};
    int nEdges = 0;
    float fMargin = 0;
    int nCasters[2] = {};     //!< parts drawn into the full and the live slice
    Vec3 vSphere = Vec3(0, 0, 0); //!< the sphere of its part of the view's frustum (its receivers): the centre
    float fSphereRadius = 0;  //!< and the radius (m)
  };
  //! A set of cascades' maps: a texture array of a slice per cascade.
  struct SCascadeMaps
  {
    CD3D12Resource pDepth;
    D3D12_CPU_DESCRIPTOR_HANDLE hDSV[XR_MAX_CASCADES + 1] = {};  //!< the slices', then all of them (CreateShadowMapArray)
    int nSRV = -1;            //!< the texture table index (a TEXTURE2DARRAY view)
  };
  //! Before the main view is drawn, its items prepared (MainItems): with d3d12_ShadowCascades and
  //! e_shadow_maps in a view with the sun, the cascades of the frame and their casters.
  void UpdateSunCascades(std::span<const SRenderItem> MainItems);
  //! With the path tracer and d3d12_PTBehind, what is behind the camera for its rays: the scene the 3D engine gives a
  //! camera at the view's position looking back (its static objects and entities, as far as the rays go), its parts
  //! only noted for the scene for rays (NoteRayOffscreenItems), not drawn. After UpdateSunCascades.
  void UpdateRayBehind();
  //! The cascades of the main view: the split, the squares, the matrices. False: none.
  bool SetupCascades(int nCascades);
  //! The maps of both sets in the size of d3d12_ShadowCascadeSize.
  bool EnsureCascadeMaps();
  //! Draws the casting parts of Items into every slice of the set m_nCascadeSet that their bounds
  //! reach. With pDrawn: the parts drawn into the set so far (PartKey), the ones in it left out,
  //! the others added.
  void DrawCascadeItems(std::span<const SRenderItem> Items, std::unordered_set<uint64> *pDrawn);
  //! Whether the sphere c, r (PartSphere; r < 0: none) reaches the cascade Cas (CascadeCull::Reaches).
  bool PartReaches(const Vec3 &c, float r, const SCascade &Cas) const;
  //! CScene::AddEf with m_bCascadeCull: true for a part of a casters' scene that no slice takes (not a caster's
  //! kind, or its sphere reaches none; a character's part stays, its box comes with the skinning), counted in
  //! m_nCascadeCulled.
  bool CascadeCullsItem(const SRenderItem &it);
  //! The level's lowest and highest terrain (m_TerrainRange), read once per level; false without a terrain.
  bool EnsureTerrainRange();
  //! The nested scene of a casters' pass (CScene::EndEf3D with m_bCascadePass): its items into the
  //! cascades' slices of the set being drawn.
  void DrawCascadeCasters(std::span<const SRenderItem> Items);
  //! SetupShadowCasterDraw in a cascade's slice: a caster of the live set only where it is not
  //! behind the full set's map.
  void SetupCascadeCaster(SDrawConstants &dc) const;
  //! The flags of a receiver of the cascades for a draw of the main view (0 elsewhere or without
  //! them): DF2_SUN_CASCADES, with bLive DF2_CASCADES_LIVE.
  uint32 CascadeReceiverFlags(bool bLive) const;
  //! Whether a box of an object's space (World) lies nearer to the view than where the last cascade
  //! blends into the shadow maps: the cascades alone shadow it there (SunCascades).
  bool IsWithinCascades(const Matrix44 &World, const Vec3 &vMin, const Vec3 &vMax) const;
  //! MakeFrameConstants: the cascades' constants where the receivers get them (else left 0).
  void SetCascadeConstants(SFrameConstants &fc) const;
  //! d3d12_ShadowDebug 1: the slices of the frame below the shadow maps.
  void DrawCascadeDebug(int nRow);
  void ReleaseCascades();
  //! e_shadow_maps (of the 3D engine) not 0: the game's shadows are on.
  bool IsShadowMapsOn();

  SCascadeMaps m_CascadeMaps[2];                      //!< the full set, the live set
  int m_nCascadeSize = 0;                             //!< the size of their slices
  SCascade m_Cascades[XR_MAX_CASCADES];
  int m_nCascades = 0;                                //!< the cascades of the frame (0: none; the frame constants)
  float m_CascadeCorners[4][3] = {};        //!< the directions of the view's frustum's edges (SetupCascades)
  Vec3 m_vCascadeAxes[3] = { Vec3(1, 0, 0), Vec3(0, 1, 0), Vec3(0, 0, 1) };   //!< the sun's frame: x, y across the maps, z towards the sun
  CShadowTint m_ShadowTint;                 //!< the terrain in the shadow (the engine's terrain shadows' colour)
  void UpdateShadowTint(std::span<const SRenderItem> MainItems);
  bool m_bCascadePass = false;                        //!< the casters of the cascades are being drawn
  bool m_bRayBehindPass = false;                      //!< UpdateRayBehind's scene is being gathered (m_bCascadePass too)
  int m_nRayBehindParts = 0;                          //!< the parts it noted in the frame
  int m_nCascadeSet = 0;                              //!< the set being drawn: 0 the full set, 1 the live set
  int m_nCascadeSlice = 0;                            //!< the slice being drawn
  int m_CascadeInstances[XR_MAX_CASCADES] = {};       //!< d3d12_CascadeInstancing: the slices the part being drawn reaches
  int m_nCascadeInstances = 0;                        //!< how many (0: one slice, m_nCascadeSlice)
  int m_nCascadeFrame = -1;                           //!< m_nFrames of the cascades (m_nCascades), when drawn
  std::unordered_set<uint64> m_CascadeDrawn;          //!< the parts drawn into the full set (DrawCascadeItems)
  std::vector<SRenderItem> m_StaticCasterItems;       //!< d3d12_StaticCasters: the full set's parts of static casters, for the live set
  std::unordered_map<uint64, Wind::SWind> m_CascadeWinds; //!< the winds of its plants by their places (PlaceKey), for the live set
  bool m_bNoteStaticCasters = false;                  //!< DrawCascadeItems notes them (while the full set is drawn)
  int m_nStaticCasterParts = 0;                       //!< the parts of them the live set got in the frame
  bool m_bCascadeCull = false;                        //!< d3d12_CascadeCull: CScene::AddEf leaves out the parts no slice takes (in the casters' scenes)
  int m_nCascadeCulled = 0;                           //!< the parts it left out in the frame
  float m_fCascadeCasterFar = 0;                      //!< the far plane of the camera towards the sun in the frame (m)
  //! The level's terrain (EnsureTerrainRange; stale after PreLoad, PostLoad).
  struct STerrainRange
  {
    bool bStale = true;
    bool bHave = false;
    float fMin = 0, fMax = 0;                         //!< its lowest and highest height (m)
  };
  STerrainRange m_TerrainRange;
  ICVar *m_pShadowMapsVar = nullptr;                  //!< e_shadow_maps, looked up on first use

  //////////////////////////////////////////////////////////////////////////
  // Hdr.cpp: the HDR pipeline of the main view (r_HDRRendering)

  //! The targets of the HDR passes, for the scene's size.
  struct SHdrState
  {
    std::vector<CD3D12Texture *> Meter;     //!< the meter's levels, the last 1 x 1 (the sum of the log2 luminance, the weight)
    CD3D12Texture *pExposure[2] = {};       //!< 1 x 1 R32_FLOAT, the adapted EV: this frame's and the frame before's
    int nExposure = 0;                      //!< pExposure's current one
    std::vector<int> MeterTables;           //!< the tables of the meter's first level's kernel (D3D12Compute.h), D3D12_FRAMES; -1 none
    int nMeterWidth = 0, nMeterHeight = 0;  //!< the scene's size Meter is for (with it pExposure, made again)
    std::vector<CD3D12Texture *> Bloom;     //!< the bloom's levels, the first half the resolve's size
    std::vector<int> KernelTables;          //!< the tables of the bloom's kernel, D3D12_FRAMES a level; -1 none
    CD3D12Texture *pLdr = nullptr;          //!< the tone mapped scene for an upscaler (R8G8B8A8; d3d12_UpscaleHdr 0)
    CD3D12Texture *pRatio = nullptr;        //!< with it and the highlight layer, the layer's ratio at the scene's size (D3D12_HIGHLIGHT_FORMAT)
    int nWidth = 0, nHeight = 0;            //!< the size of the resolve Bloom, pLdr and pRatio are for
    CD3D12Texture *pLight = nullptr;        //!< d3d12_UpscaleHdr 1: the scene's light for the upscaler (D3D12_HDR_FORMAT, HdrSceneLight)
    CD3D12Texture *pExposureScale = nullptr;  //!< and its exposure's factor (1 x 1 R32_FLOAT)
    bool bAdapted = false;                  //!< pExposure[nExposure] holds an adapted EV
    int nMeteredFrame = -1;                 //!< m_nFrames of the last meter (MeterHdr)
    ComPtr<ID3D12Resource> pHdrColor;       //!< the device's HDR target nHdrColorSRV is of (kept: a new one is never at its address)
    int nHdrColorSRV = -1;
    ComPtr<ID3D12Resource> pDepth;          //!< d3d12_HDRDebug 3 (the sky mask): the scene's depth buffer nDepthSRV is of (kept, as pHdrColor)
    int nDepthSRV = -1;
    // d3d12_ExposureMeter 1 (Shaders/Exposure.hlsl), made when first used:
    CD3D12Resource pExposureWords;          //!< the histogram's XR_EXPOSURE_WORDS (a raw UAV, always in UNORDERED_ACCESS)
    CD3D12Texture *pExposureTarget = nullptr;   //!< 1 x 1 R32G32B32A32_FLOAT: the target EV, the mean, the sky's ceiling and share
    std::vector<int> ExposureTables;        //!< the kernels' tables, D3D12_FRAMES
    bool bExposureFailed = false;           //!< no buffer, target or kernels: the old meter
    bool bExposureHistogram = false;        //!< this frame's target is the histogram's
  };

  //! At the start of the main view's 3D scene (BeginScene3D): its targets bound, HDR (with
  //! r_HDRRendering) or not, with an upscaler or not (BeginUpscale).
  void BeginMainScene();
  //! After its EF_EndEf3D, before the screen effects: the scene tone mapped (HDR) and upscaled
  //! (UpscaleScene) into the back buffer, which is bound again.
  void EndMainScene();
  //! The HDR passes over the scene (pScene in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE, its
  //! SRV nSceneSRV, nWidth x nHeight): the meter (MeterHdr), the bloom and the resolve, into the
  //! back buffer, or with bToTexture into m_Hdr.pLdr, which it returns (nullptr: the back buffer, or
  //! no targets). pDepth is the scene's depth buffer (read through an SRV of DepthFormat), for the
  //! sky mask of d3d12_HDRDebug 3: in DEPTH_WRITE for the back buffer (the pass binds it read
  //! only), readable already with bToTexture (the upscaler's). bLight: pScene holds the scene's
  //! light (HdrSceneLight's, upscaled), the meter taken from the scene this frame already; no
  //! volumetric light then (it is in the light) and no depth.
  CD3D12Texture *ResolveHdr(int nSceneSRV, ID3D12Resource *pScene, int nWidth, int nHeight, bool bToTexture, ID3D12Resource *pDepth,
                            DXGI_FORMAT DepthFormat, bool bLight = false);
  //! The meter and the adaptation of the exposure from the scene (as ResolveHdr's), and the HDR
  //! statistics' histogram; bDepthReadable as DispatchExposure's. False: no targets.
  bool MeterHdr(int nSceneSRV, ID3D12Resource *pScene, int nWidth, int nHeight, ID3D12Resource *pDepth, DXGI_FORMAT DepthFormat,
                bool bDepthReadable);
  //! d3d12_UpscaleHdr 1, after MeterHdr: the scene's light, through the volumetric light (this
  //! frame's froxels at the depth pDepth, readable already) and not exposed, into m_Hdr.pLight
  //! (the scene's size), which it returns, and the exposure's factor into m_Hdr.pExposureScale, for
  //! the upscaler; ResolveHdr with bLight tone maps its picture. nullptr: no targets, or no meter.
  CD3D12Texture *HdrSceneLight(int nSceneSRV, int nWidth, int nHeight, ID3D12Resource *pDepth, DXGI_FORMAT DepthFormat);
  //! m_Hdr.nDepthSRV for pDepth (a new view when it changes). -1: none.
  int HdrDepthSRV(ID3D12Resource *pDepth, DXGI_FORMAT DepthFormat);
  //! This frame's table of the bloom's kernel for level nPass (m_Hdr.KernelTables). The GPU is done
  //! with the one of the frame D3D12_FRAMES before. -1: none.
  int GetHdrKernelTable(size_t nPass) const;
  //! The meter's first level by the kernel (Shaders/Meter.hlsl) from pScene, dc the constants of its
  //! pass (HDR_LUMINANCE). False: not by the kernel (other taps, no table), the pass draws it.
  bool DispatchMeter(ID3D12Resource *pScene, const SDrawConstants &dc);
  //! d3d12_ExposureMeter 1: the histogram of pScene (nWidth x nHeight, in PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE) and
  //! the target EV from it into m_Hdr.pExposureTarget (Shaders/Exposure.hlsl). pDepth (read through an SRV of DepthFormat) for
  //! the sky: readable already with bDepthReadable, else in DEPTH_WRITE (read meanwhile). False: none (no kernels, no buffer).
  bool DispatchExposure(ID3D12Resource *pScene, int nWidth, int nHeight, ID3D12Resource *pDepth, DXGI_FORMAT DepthFormat, bool bDepthReadable);
  //! m_Hdr's buffer, target and tables of DispatchExposure, made when first needed. False: none.
  bool EnsureExposureTargets();
  void ReleaseExposureTargets();
  //! Level nLevel of the bloom by the kernel (Shaders/Bloom.hlsl) from pSource (nSourceWidth x
  //! nSourceHeight; the scene, or the level before in PIXEL_SHADER_RESOURCE), dc the constants of its
  //! pass (HDR_BLOOM_DOWN). False: not by the kernel (the level before is not twice its size, no
  //! table), the pass draws it.
  bool DispatchBloomLevel(size_t nLevel, ID3D12Resource *pSource, int nSourceWidth, int nSourceHeight, const SDrawConstants &dc);
  //! The resolve's pass over the whole back buffer; with the highlight layer it writes the layer
  //! too (HdrOutput.cpp).
  void DrawHdrToBackBuffer(const SDrawConstants &dc);
  //! A full screen pass of the HDR program into what is bound, whatever the engine's viewport and
  //! scissors; nTarget and nColorFormat as SPipelineKey's.
  void DrawHdrFullScreen(const SDrawConstants &dc, uint8 nTarget, uint8 nColorFormat);
  //! A pass of the HDR program into pTarget, with the blend of nState; with pRatio (the layer's
  //! ratio at pTarget's size) PSHighlight writes it too.
  void DrawHdrPass(CD3D12Texture *pTarget, const SDrawConstants &dc, uint32 nState = 0, CD3D12Texture *pRatio = nullptr);
  //! m_Hdr's meter (its levels, the EV, the first level's tables) for a scene of nWidth x nHeight,
  //! made when it changes (the EV starting anew). False: none.
  bool EnsureMeterTargets(int nWidth, int nHeight);
  void ReleaseMeterTargets();
  //! m_Hdr's bloom for a resolve of nWidth x nHeight (and pLdr with bLdr, pRatio with it and the
  //! highlight layer), made when it changes. False: none.
  bool EnsureHdrTargets(int nWidth, int nHeight, bool bLdr);
  void ReleaseHdrTargets();
  //! m_Hdr.pLight (nWidth x nHeight) and pExposureScale of HdrSceneLight. False: none (logged).
  bool EnsureSceneLightTargets(int nWidth, int nHeight);
  void ReleaseSceneLightTargets();
  //! The device's HDR target and its texture table entry.
  void ReleaseHdrColor();
  //! The sky mask's depth buffer and its view (d3d12_HDRDebug 3), released when the view is off or the HDR colour made anew.
  void ReleaseHdrDepth();
  void ReleaseHdr();
  //! The frame dump's lines: the settings, the meter and the EV read back.
  void DumpHdr();
  //! The ACES fit's soft toe for the resolve (d3d12_ToneMapToe, 0.005 to 0.1; 0: none, the fit's curve black below 0.00325).
  float ToneMapToe() const { return CV_d3d12_ToneMapToe > 0 ? std::clamp(CV_d3d12_ToneMapToe, 0.005f, 0.1f) : 0.0f; }
  //! The frame dump's line of what the HDR pipeline holds (also with r_HDRRendering 0: nothing then).
  void DumpHdrTargets();
  //! With r_HDRRendering, drawing into a target of D3D12_HDR_FORMAT (the main scene, the water's
  //! reflection, the environment cubes) outside heat vision.
  bool IsHdrTarget() const;
  //! There: the factor of a colour that makes white's light fLight times brighter (HdrEncode in
  //! Shaders/HdrLight.hlsli, as the resolve decodes it); else 1. For what the HDR pipeline draws
  //! brighter than the game: the glow maps (d3d12_HDRGlow).
  float HdrBoost(float fLight) const;
  //! There: a light added (a flare, a corona, an additive sprite or surface, drawn
  //! with the blend nState) fLight times brighter in its core (DF2_HDR_CORE), its soft edge as the
  //! game's: the sun (d3d12_HDRSun), what glows (d3d12_HDRGlow). Else nothing.
  //! fHue > 0 (a lamp's: HdrGlowHue): then the light as a whole colour at most fHue in its brightest channel.
  void SetHdrCore(SDrawConstants &dc, float fLight, uint32 nState, float fHue = 0) const;
  //! In the HDR targets the most a lamp's glow and corona bring in their brightest channel, the colour scaled as a
  //! whole (d3d12_HDRGlowHue, at least 0.25); 0: none (not an HDR target, or the cvar 0).
  float HdrGlowHue() const;
  //! The exposure the resolve will apply, for the frame's constants (SFrameConstants::vHdr.zw): fTex the adapted EV's
  //! 1 x 1 target's texture table index + 1 (0: none, not adapted or not automatic), fComp d3d12_Exposure; both 0
  //! outside the HDR targets.
  void HdrExposureRef(float &fTex, float &fComp) const;
  //! There: the light of the sky towards the sun times d3d12_HDRSky (DF2_SKY_GLOW,
  //! SFrameConstants::vHdr), with a sun in the scene; else 1.
  float HdrSkyGlow() const;
  //! The power of the cosine of the angle to the sun that glow falls off with: a half at
  //! d3d12_HDRSkyAngle (SFrameConstants::vHdr.y).
  float HdrSkyGlowPower() const;

  SHdrState m_Hdr;
  bool m_bHdrScene = false;                 //!< BeginMainScene .. EndMainScene: the main scene draws in D3D12_HDR_FORMAT
  //! The light the exposure brings the meter's mean to (log2): EV 0 is the game's daylight (Training's
  //! beach and hills from above read -2.56 and -2.69).
  static constexpr float HDR_EXPOSURE_KEY_LOG2 = -2.6f;

  //////////////////////////////////////////////////////////////////////////
  // HdrStats.cpp: the HDR statistics (d3d12_DisplayHDR, d3d12_HDRLog)

  //! A frame's statistics (Shaders/HdrStats.hlsl's words) and the settings they were taken with.
  struct SHdrStatsFrame
  {
    int nFrame = -1;                        //!< m_nFrameID of the frame (-1: none)
    bool bScene = false;                    //!< the scene's histogram is in Words
    bool bOutput = false;                   //!< the output's nits are
    uint32 Words[XR_HDR_STAT_WORDS] = {};
    int nToneMap = 0;                       //!< d3d12_ToneMap, d3d12_ToneMapKnee
    float fKnee = 0;
    bool bAuto = false;                     //!< the automatic exposure, its range
    float fExposureMin = 0, fExposureMax = 0;
    bool bHistogram = false;                //!< its meter the histogram (d3d12_ExposureMeter 1), its window's shares
    float fLow = 0, fHigh = 0;
    float fBloom = 0;                       //!< d3d12_Bloom
    bool bVolumetric = false;               //!< the volumetric light in the resolve
    EDisplayOutput Output = EDisplayOutput::Sdr;   //!< the display's output
    bool bCapture = false;                  //!< the output's nits are of an HDR10 capture (ReadFrameHdr10)
    float fPaperWhite = 0, fPeak = 0;       //!< the levels of the output's nits
    Vec3 vCamera = Vec3(0, 0, 0);           //!< the view camera's position at the frame's end (the log's)
    bool bLog = false;                      //!< d3d12_HDRLog was on: the frame's line goes to the log when it is read back
  };

  //! The words on the GPU and their copies to read back.
  struct SHdrStatsState
  {
    CD3D12Resource pWords;                  //!< XR_HDR_STAT_WORDS (a raw UAV), its state kept by the device (TrackState)
    CD3D12Resource pReadback;               //!< D3D12_FRAMES copies of them, a frame slot each
    std::vector<int> Tables;                //!< the kernels' tables, D3D12_FRAMES each: the histogram's, the output's
    int nFrame = -1;                        //!< m_nFrames of the frame whose words are being added up (cleared then)
    SHdrStatsFrame Cur;                     //!< its settings and what was added up
    SHdrStatsFrame Slots[D3D12_FRAMES];     //!< what each slot's copy was taken with (its words when read back)
    SHdrStatsFrame Last;                    //!< the newest frame read back
    bool bFailed = false;                   //!< no buffers or kernels: none
    std::unique_ptr<FILE, SFileClose> pLog; //!< XRenderD3D12_hdr.txt, open while frames of d3d12_HDRLog are read
    bool bLogStarted = false;               //!< it was opened in this run: opened again, it is added to
  };

  //! d3d12_DisplayHDR or d3d12_HDRLog is on (and the kernels are there).
  bool WantHdrStats() const;
  //! The words of this frame cleared and ready for the kernels (the first call of a frame: the words
  //! of the frame D3D12_FRAMES back read); false: none.
  bool BeginHdrStats();
  //! In ResolveHdr after the adaptation: the histogram of pScene (nWidth x nHeight, in
  //! PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE) exposed by fCompensation plus, with
  //! bAdapted, the adapted EV; with bMeter the meter's mean of this frame too.
  void DispatchHdrHistogram(ID3D12Resource *pScene, int nWidth, int nHeight, float fCompensation, bool bAdapted, bool bMeter, bool bVolumetric);
  //! The output's nits (once a frame) from the frame target and the highlight layer, both in
  //! PIXEL_SHADER_RESOURCE (the output pass, ReadFrameHdr10's).
  void DispatchHdrOutputStats(bool bCapture);
  //! Before EndFrame: this frame's words to its slot's copy; without statistics this frame, the frame
  //! D3D12_FRAMES back read all the same (none left for when they are on again).
  void EndHdrStats();
  //! The words of the frame D3D12_FRAMES back (this slot's copy) into m_HdrStats.Last, and its line
  //! to d3d12_HDRLog's file if the log was on in that frame.
  void ReadHdrStats();
  void LogHdrStats(const SHdrStatsFrame &f);
  void ReleaseHdrStats();

  SHdrStatsState m_HdrStats;

  //////////////////////////////////////////////////////////////////////////
  // Volumetric.cpp: the volumetric light of the main view (d3d12_VolumetricLight)

  //! Its froxels.
  struct SVolumetricState
  {
    CD3D12Texture *pFroxels[2] = {};        //!< the light scattered and the extinction (RGBA16F): this frame's and the frame before's
    int nFroxels = 0;                       //!< pFroxels' current one
    CD3D12Texture *pIntegrated = nullptr;   //!< the light scattered towards the camera up to each froxel's far end, the transmittance
    int nIntegratedSRV = -1;                //!< its Texture3D SRV in the texture table
    std::vector<int> Tables;                //!< the kernels' tables, D3D12_FRAMES each: the injection's, the integration's
    int nWidth = 0, nHeight = 0;            //!< the froxels across and down the view
    ComPtr<ID3D12Resource> pDepth;          //!< the depth buffer nDepthSRV is of (kept: a new one is never at its address)
    int nDepthSRV = -1;
    float PrevViewProj[16] = {};            //!< the view's world to clip of the last update
    int nFrame = -1;                        //!< m_nFrames of the last update
    float fNear = 0, fFar = 0;              //!< the volume's depths in it
    float fM22 = 0, fM32 = 0;               //!< its projection's terms of the depth (SFrameConstants::vDepthParams)
    float fOutdoor = 0;                     //!< how much of the air there is: 0 indoors where the outdoor lights do not reach, 1 elsewhere
    int nOutdoorFrame = -1;                 //!< m_nFrames of fOutdoor's last step
    float fIndoors = 0;                     //!< with the sun by rays, how much of the indoor air's density (d3d12_VolumetricLightIndoors) there is: 1 indoors, 0 elsewhere
    CD3D12Texture *pSunStates = nullptr;    //!< d3d12_VolumetricLightRays: the sun's state at each froxel's point (R8_SNORM, VolumetricRays.hlsl)
    int nSunStatesSRV = -1;                 //!< its Texture3D SRV (copied into the injection's table)
    int nSunTable = -1;                     //!< its kernel's UAV table (COMPUTE_UAVS: u0 the states)
    bool bRays = false;                     //!< the update of nFrame had the sun by rays
    CD3D12Resource pCover;                  //!< d3d12_VolumetricLightCover: the main view's colour before its blended draws by the camera
    int nCoverSRV = -1;
    int nCoverWidth = 0, nCoverHeight = 0;
    DXGI_FORMAT CoverFormat = DXGI_FORMAT_UNKNOWN;
    int nCoverFrame = -1;                   //!< m_nFrames of the last copy into pCover
    int nCoverTried = -1;                   //!< m_nFrames of the last try (once a frame, also when it failed)
    bool bCoverFailed = false;              //!< pCover could not be made at its size and format: not tried again at them
  };

  //! Before the HDR resolve of the main view (EndMainScene, or with an upscaler UpscaleScene after
  //! the scene's targets; not in heat vision or under water): the froxels for this frame
  //! (Shaders/Volumetric.hlsl), which the resolve takes at the depth of pDepth (read through an SRV
  //! of DepthFormat). False: none.
  bool UpdateVolumetricLight(ID3D12Resource *pDepth, DXGI_FORMAT DepthFormat);
  //! The resolve's constants of this frame's froxels (HDR_VOLUMETRIC). False: none this frame.
  bool SetVolumetricConstants(SDrawConstants &dc) const;
  //! d3d12_VolumetricLightRays with the sun's shadow by rays or the path tracer (WantsRaySun): the volumetric light's sun
  //! by rays through the scene for rays (Shaders/VolumetricRays.hlsl), indoors as well.
  bool WantsVolumetricRays() const;
  //! The shafts of sunlight are the volumetric light's by rays: the frame before's update had them and they are still
  //! wanted. The planes of TemplMuzzleFlash_Auto that stand for them (Training's bunker) are then not drawn.
  bool HasVolumetricShafts() const;
  //! true: the main view's depth buffer readable by the resolve (DEPTH_READ, bound read only); false:
  //! writable again.
  void SetVolumetricDepthRead(bool bRead);
  //! The same for the depth buffer pDepth (the sky mask of d3d12_HDRDebug 3 too).
  void SetDepthRead(ID3D12Resource *pDepth, bool bRead);
  //! m_Volumetric's targets and tables for nWidth x nHeight froxels, made when it changes. False: none.
  bool EnsureVolumetricTargets(int nWidth, int nHeight);
  //! m_Volumetric's sun states and their UAV table, for its froxels (made once a size). False: none.
  bool EnsureVolumetricSunStates();
  //! The sun's states at the froxels' points of this frame by rays (VolumetricRays.hlsl), the pass constants CB at b2.
  //! False: none (the scene for rays not built this frame).
  bool DispatchVolumetricSun(D3D12_GPU_VIRTUAL_ADDRESS CB, UINT nGroupsX, UINT nGroupsY);
  //! d3d12_VolumetricLightCover: the item of the main view's blended list before which its scene is copied
  //! (VolumetricCover.h), which the resolve compares with the scene after the list; -1: none.
  int VolumetricCoverAt(std::span<const SRenderItem> Items) const;
  //! That copy, tried once a frame.
  void CopyVolumetricCover();
  void ReleaseVolumetricLight();

  SVolumetricState m_Volumetric;

  //////////////////////////////////////////////////////////////////////////
  // HdrOutput.cpp: the HDR output to the display (d3d12_HDROutput)

  //! XRenderD3D12_ReadFrameHdr10 (HdrOutput.cpp): the current frame through the output pass in
  //! HDR10 (PQ, Rec. 2020), R10G10B10A2 rows of nPitch bytes into pDst. The highlight layer is on
  //! from the first call on (pDst NULL: only that, and the size and the levels).
  bool ReadFrameHdr10(void *pDst, int nPitch, int *pWidth, int *pHeight, float *pPaperWhite, float *pPeak);
  //! The output for the next frames (after EndFrame): what d3d12_HDROutput asks for, if
  //! r_HDRRendering is on and the display is in HDR; the highlight layer also for ReadFrameHdr10.
  void UpdateHdrOutput();
  //! The display's read only variables for the menu's HDR page (d3d12_HDRDisplayOn, ..Peak, ..FullFrame, ..White).
  void PublishHdrDisplay(const SDisplayInfo &Info);
  //! d3d12_HDROutputState: SDR, HDR10 or scRGB, after "SDR: " why the output wanted is SDR.
  void PublishHdrState(EDisplayOutput Output, const std::string &Reason);
  //! The light of paper white (the frame's white) and of the peak, in nits, of the display as it is.
  void GetHdrLevels(const SDisplayInfo &Info, float &fPaperWhite, float &fPeak) const;
  //! The device's frame target and highlight layer in the texture table (again when made anew);
  //! false: there are none.
  bool UpdateLayerSRVs();
  //! The output pass's constants (Hdr.hlsl, HDR_OUTPUT) for Output.
  SDrawConstants HdrOutputConstants(EDisplayOutput Output) const;
  //! Before EndFrame with an HDR output: the frame and its highlights into the swap chain's buffer; in SDR the frame
  //! through the menu's gamma (DrawSdrGamma).
  void DrawHdrOutput();
  //! HDR_DISPLAY_GAMMA and its curve (r_Gamma, r_Brightness, r_Contrast; DisplayGamma.h) into dc; false: they change nothing.
  bool SetGammaConstants(SDrawConstants &dc);
  void DrawSdrGamma();
  //! The frame dump's line (and the share of the frame the highlight layer has the scene of).
  void DumpHdrOutput();
  void ReleaseHdrOutput();
  //! In the constants of the resolve and the upscaler's picture: the highlight layer's.
  void SetHighlightConstants(SDrawConstants &dc) const;
  //! The frame average limit (d3d12_HDRFrameAverage) in nits for the display as it is: its full
  //! frame light (or d3d12_HDRFullFrame) times the cvar; 0: none (off, not known, or at the peak or
  //! above, where no frame gets to).
  float GetFrameAverageLimit(const SDisplayInfo &Info, float fPeak) const;
  //! Before the output pass and the HDR statistics' output nits, once a frame: the limit's kernels
  //! (Shaders/FrameAverage.hlsl) on the frame target and the highlight layer, both in
  //! PIXEL_SHADER_RESOURCE, in a GPU section of their own ("hdr frame average"), szSection the one
  //! after; true: its target holds this frame's factor of the highlights.
  bool LimitFrameAverage(const char *szSection);
  //! Its buffer, target and tables (false: none, the limit off for good).
  bool EnsureFrameAverage();
  void ReleaseFrameAverage();
  //! Its target when it holds this frame's factor, else nullptr.
  CD3D12Texture *FrameAverageTarget() const;

  struct SHdrOutputState
  {
    float fPaperWhite = 203, fPeak = 1000;  //!< the levels in use (nits)
    std::string Reason;                     //!< why the output is SDR (logged when it changes)
    int nLogged = -1;                       //!< the EDisplayOutput logged
    bool bCapture = false;                  //!< ReadFrameHdr10 was called: the highlight layer stays on
    CD3D12Texture *pCapture = nullptr;      //!< ReadFrameHdr10's target (D3D12_HDR10_FORMAT)
    std::vector<uint8> Pixels;              //!< its pixels read back
    ComPtr<ID3D12Resource> pFrame, pHighlight;   //!< the device's the SRVs are of
    int nFrameSRV = -1, nHighlightSRV = -1;
    ComPtr<ID3D12Resource> pGammaFrame;     //!< the frame DrawSdrGamma's SRV is of
    int nGammaSRV = -1;
    ICVar *pGamma[4] = {};                  //!< r_Gamma, r_Brightness, r_Contrast, r_NoHWGamma
    float fFrameAverage = 0;                //!< the frame average limit in use (nits; 0: none)
    CD3D12Resource pFallWords;              //!< its sums and its factor (Shaders/FrameAverage.hlsl, XR_FALL_*), a raw UAV
    CD3D12Texture *pFall = nullptr;         //!< its 1 x 1 target (R32G32B32A32_FLOAT: x the factor)
    std::vector<int> FallTables;            //!< its kernels' tables, a frame slot each
    int nFallFrame = -1;                    //!< m_nFrames of the frame its kernels last ran in
    bool bFallFailed = false;               //!< no buffer, target or kernels: no limit
    ICVar *pTestRect = nullptr;             //!< d3d12_HDROutputTestRect
    ICVar *pState = nullptr;                //!< d3d12_HDROutputState
    std::string State = "SDR";              //!< its value
    //! The display's read only variables (d3d12_HDRDisplayOn, ..Peak, ..FullFrame, ..White) and their values (set when they change).
    ICVar *pDisplay[4] = {};
    float fDisplay[4] = { -1, 0, 0, 0 };
    int nDisplayPoll = 0;                   //!< frames until the display's variables are read again with the output off
  };
  //! d3d12_HDROutputTestRect's default: the free area of the menu's HDR page (08-hdr-page.patch).
  static constexpr const char HDR_TEST_RECT[] = "0.2625 0.5533 0.9625 0.7567";
  SHdrOutputState m_HdrOut;

  //////////////////////////////////////////////////////////////////////////
  // ColorGrading.cpp: the colour grading of the HDR pipeline's resolve

  //! The table of the graded display colours and the settings it was made with.
  struct SColorGrading
  {
    CD3D12Texture *pLut = nullptr;          //!< HDR_COLOR_LUT_SIZE^2 x HDR_COLOR_LUT_SIZE, R16G16B16A16_UNORM; nullptr: none (neutral)
    bool bMade = false;                     //!< pLut is of the settings below
    float fSaturation = 1, fContrast = 1, fTemperature = 0, fTint = 0, fLutAmount = 1;
    std::string LutFile;                    //!< d3d12_ColorLut
    std::string LoadedFile;                 //!< the .cube file Cube was read from (an error leaves Cube empty)
    int nCubeSize = 0;                      //!< its LUT_3D_SIZE, 0: none
    std::vector<float> Cube;                //!< its rows, r g b, red changing fastest
    float CubeMin[3] = { 0, 0, 0 }, CubeMax[3] = { 1, 1, 1 };   //!< its domain
  };

  //! The table for the current settings, made when they changed (ColorGrading.cpp): its texture
  //! table index, -1 when every setting is neutral (or it could not be made).
  int UpdateColorGrading();
  //! Reads the .cube file szPath into m_Grading.Cube; false with Error.
  bool LoadColorCube(const char *szPath, std::string &Error);
  void ReleaseColorGrading();

  SColorGrading m_Grading;
  ICVar *m_pColorLutVar = nullptr;          //!< d3d12_ColorLut

  //////////////////////////////////////////////////////////////////////////
  // PostFx.cpp: the screen effects (CScene::GetScreenFx)

  //! A blur of the scene: the copy of the back buffer reduced by a whole factor, then blurred.
  struct SPostBlur
  {
    CD3D12Texture *pTex[2] = {};  //!< the result in [0], and a scratch
    int nWidth = 0, nHeight = 0;  //!< their size
    int nFactor = 1;              //!< the back buffer's size over theirs
  };

  //! After the main view's 3D scene: the screen effects asked for, over the scene drawn.
  void DrawScreenEffects();
  //! Night vision, the screen blur, the flash bang and (bFade) the fade in one pass over a copy of the scene.
  void DrawScreenComposite(const SScreenFxState &fx, bool bBlur, bool bFade);
  //! The targets of Blur for the back buffer reduced by nFactor (made when it changes). False: none.
  bool EnsurePostBlur(SPostBlur &Blur, int nFactor);
  //! The scene into Blur.pTex[0]: reduced, then a gaussian of fSigma of its texels across and down.
  void DrawPostBlur(SPostBlur &Blur, float fSigma);
  //! A pass of the post program into pTarget (one of the blur targets), blended by nState's blend.
  void DrawPostPass(CD3D12Texture *pTarget, const SDrawConstants &dc, uint32 nState = GS_NODEPTHTEST);
  //! The render mode of the menu's video options (r_RenderMode with r_Glare on, d3d12_RenderMode): 1 improved,
  //! 2 paradise, 3 cold, 4 cartoon; 0 none.
  int RenderMode() const;
  //! The render modes' outdoor share, once a frame of the main view (RenderModeOutdoor.h): towards 0 with the camera in
  //! a vis area the outdoor lights do not reach, else towards 1.
  void UpdateRenderModeOutdoor();
  //! The mip bias the render mode gives every texture of the frame (the cartoon's softer textures), else 0.
  float RenderModeMipBias() const;
  //! The render mode nMode over the scene drawn, as the original's screen process draws it (PostFx.cpp).
  void DrawRenderMode(int nMode);
  //! The render modes' targets (made once). False: none.
  bool EnsureRenderModeTargets();
  void ReleaseRenderModeTargets();
  void ReleasePostBlur(SPostBlur &Blur);
  //! The share of the frame before in this one (r_MotionBlur, r_MotionBlurAmount, the frame time); 0: none.
  float MotionBlurShare();
  //! A full screen draw blended (SRCALPHA, INVSRCALPHA) over the back buffer: the texture nTexSRV
  //! times vColor; its alpha too with bAlpha, else the back buffer's alpha stays.
  void DrawPostBlend(int nTexSRV, const float vColor[4], bool bAlpha);
  void ReleaseMotionHistory();
  void ReleaseScreenEffects();

  SPostBlur m_PostGlow;                     //!< about POST_BLUR_ROWS rows: night vision's glow, the flash's afterimage
  SPostBlur m_PostSoft;                     //!< the screen blur's (its own radius)
  CD3D12Texture *m_pPostGhost = nullptr;    //!< the flash bang's afterimage: the glow blur at the start of the flash
  bool m_bFlashGhost = false;               //!< m_pPostGhost holds the current flash's afterimage
  float m_fFlashSeen = 0;                   //!< the flash's share in the last frame (0: none)
  CD3D12Resource m_pMotionHistory;          //!< motion blur: the frame before, as the screen effects left it before the fade
  int m_nMotionHistorySRV = -1;
  int m_nMotionHistoryWidth = 0, m_nMotionHistoryHeight = 0;
  int m_nMotionHistoryFrame = -1;           //!< the m_nFrames it was copied in
  ICVar *m_pMotionBlur = nullptr;           //!< r_MotionBlur, looked up on first use
  ICVar *m_pMotionBlurAmount = nullptr;     //!< r_MotionBlurAmount
  mutable ICVar *m_pGlare = nullptr;        //!< r_Glare (the render modes need it on), looked up on first use
  mutable ICVar *m_pRenderModeVar = nullptr; //!< r_RenderMode
  CD3D12Texture *m_pRmDown = nullptr;       //!< the render modes: the scene at 256 x 256 (RGBA8)
  CD3D12Texture *m_pRmQuarter = nullptr;    //!< on a large screen its quarter first (RGBA8)
  CD3D12Texture *m_pRmGlare[2] = {};        //!< the glare at 128 x 128, and a scratch for its blur
  CD3D12Texture *m_pRmAdapt = nullptr;      //!< the adapted luminance (1 x 1 RGBA8, kept between frames as the original's)
  CD3D12Texture *m_pRmLayer = nullptr;      //!< with the highlight layer: its copy before the render mode's pass
  bool m_bRmAdaptCleared = false;           //!< m_pRmAdapt holds a value (black at first)
  float m_fRmAdaptTime = 0;                 //!< the time since its last step
  float m_fRmOutdoor = 0;                   //!< the glare's outdoor share (UpdateRenderModeOutdoor), 0 indoors to 1
  bool m_bRmIndoors = false;                //!< its target this frame was 0 (the camera indoors)
  int m_nRmOutdoorFrame = -1;               //!< the m_nFrames it last stepped in

  //////////////////////////////////////////////////////////////////////////
  // Flares.cpp: the sun's flare and the coronas of the lights

  //! In the main view's blended list, after the rest of the 3D scene: tests and draws the flares
  //! of the scene (its Flare items, the coronas of its lights), with r_Coronas.
  void DrawFlares(std::span<const SRenderItem> Items);
  //! The glow of a procedural flare (eDC_ProcFlare) around the vertices of its element's chunk,
  //! placed in the world by World.
  void DrawProcFlare(const SRenderItem &it, const Matrix44 &World);
  //! After the BeginFrame of a frame slot: the results of its last frame's tests into the flares'
  //! objects.
  void ReadFlareTests();
  //! CCObject::RemovePermanent: the results still to come for pObj are dropped.
  void ForgetFlare(const CCObject *pObj);
  //! The texture of a corona's map (loaded on first use), nullptr when it is not found.
  CTexture *GetFlareTexture(const std::string &Map);
  //! With r_checkSunVis 2: the mask of how much sky there is around the sun at the pixel (sx, sy)
  //! of the screen (m_pSunMask); false when it could not be made.
  bool DrawSunMask(float sx, float sy);
  void ReleaseFlares();

  //! A visibility test waiting for its result: the flare's object, the area of its square on the
  //! screen in pixels.
  struct SFlareTest
  {
    CCObject *pObj;
    float fArea;
  };
  static constexpr int FLARE_SLOTS = 2;     //!< D3D12_FRAMES
  std::vector<SFlareTest> m_FlareTests[FLARE_SLOTS];  //!< by frame slot, in the order of its occlusion queries
  std::vector<std::pair<std::string, CTexture *>> m_FlareTextures;  //!< GetFlareTexture's maps so far (released with every texture)
  ICVar *m_pCoronas = nullptr;              //!< r_Coronas, looked up on first use
  ICVar *m_pCoronaSizeScale = nullptr;      //!< r_CoronaSizeScale
  ICVar *m_pCoronaFade = nullptr;           //!< r_CoronaFade
  ICVar *m_pCheckSunVis = nullptr;          //!< r_checkSunVis
  CD3D12Texture *m_pSunPatch = nullptr;     //!< DrawSunMask: the sky around the sun
  CD3D12Texture *m_pSunMask = nullptr;      //!< DrawSunMask: the mask

  //////////////////////////////////////////////////////////////////////////
  // Beams.cpp: the beams of the lights

  //! DrawFlares, before the flares (whatever r_Coronas): the beam of every light of the scene
  //! whose shader has one (CShader::GetBeam).
  void DrawBeams();
  //! A beam's cone model: its vertices (position, normal) and triangles, the length (its box's
  //! largest x) and the radius (its box's largest y).
  struct SBeamModel
  {
    std::vector<Vec3> Pos, Normals;
    std::vector<ushort> Inds;
    Vec3 vBoxMin = Vec3(0, 0, 0), vBoxMax = Vec3(0, 0, 0);
    float fLength = 0, fRadius = 0;
  };
  //! The model of that file (I3DEngine::MakeObject on first use, copied, the object released);
  //! nullptr when it could not be read.
  const SBeamModel *GetBeamModel(const std::string &Name);
  std::vector<std::pair<std::string, SBeamModel>> m_BeamModels;   //!< GetBeamModel's models so far

  //////////////////////////////////////////////////////////////////////////
  // State (public: the subsystems' files use it)

  std::unique_ptr<CD3D12Device> m_pDevice;
  std::unique_ptr<CD3D12Upload> m_pUpload;
  std::unique_ptr<CD3D12Descriptors> m_pDescriptors;
  std::unique_ptr<CD3D12Pipeline> m_pPipeline;
  std::unique_ptr<CD3D12Compute> m_pCompute;
  std::unique_ptr<CD3D12Nrd> m_pNrd;        //!< the path tracer's NVIDIA NRD (UpdatePathNrd; NrdHost.h)
  std::unique_ptr<CD3D12RayScene> m_pRayScene;
  bool m_bRayTlas = false;                  //!< the scene being captured gets a TLAS (BuildRayScene)
  std::unique_ptr<CTextureManager> m_pTextures;
  std::unique_ptr<CShaderManager> m_pShaders;
  std::unique_ptr<CScene> m_pScene;

  HWND m_hWnd = nullptr;
  bool m_bOwnWindow = false;
  int m_nWidth = 0, m_nHeight = 0;    //!< GetWidth / GetHeight
  int m_nColorBits = 32, m_nDepthBits = 24, m_nStencilBits = 8;
  bool m_bFullScreen = false;
  int m_nCVarWidth = 0, m_nCVarHeight = 0;  //!< r_Width / r_Height last applied
  RECT m_rcWindowed = {};             //!< the window's outer rect when full screen began (empty: started full screen)
  char m_szDisplayDevice[CCHDEVICENAME] = {};  //!< the display whose mode SetDisplayMode changed (empty: none)
  bool m_bAppActive = true;           //!< WM_ACTIVATEAPP: the game has the focus
  WNDPROC m_pfnGameWndProc = nullptr; //!< the window procedure before ours (FarCry.exe's)
  char m_cType = R_DX9_RENDERER;      //!< SetType
  bool m_bSwapBuffers = true;         //!< EnableSwapBuffers
  bool m_bVSync = false;
  int m_nFrameID = 65535;             //!< GetFrameID, from 65535; the engine keeps a pointer to it (EFQ_Pointer2FrameID)
  int m_nFrames = 0;                  //!< frames ended by Update
  //! The main view's camera cut to another shot in this frame (NoteCameraCut, d3d12_CutReset): the histories of the
  //! screen start again (the upscaler's, the rays' denoisers', the path tracer's, the volumetric light's).
  bool IsCameraCut() const { return m_nCutFrame == m_nFrames; }
  int m_nFramePolygons = 0;           //!< the triangles drawn since the last Update (DrawGeometry)
  int m_nPolygons = 0;                //!< GetPolyCount: the triangles of the frame the last Update ended
  int m_nFrameDraws = 0;              //!< the draws since the last Update (DrawGeometry)
  int m_nFramePSOChanges = 0;         //!< of them, those with another pipeline state than the draw before
  int m_nFrameAlphaCoverage = 0;      //!< of them, those with alpha to coverage (SPipelineKey::bAlphaToCoverage; the frame dump)
  uint32 m_nFrameDrawBytes = 0;       //!< the bytes of their constants written (b1 and b3, Shaders/Constants.h)
  int m_nFrameDrawExt[DrawExt::REASON_NUM] = {};  //!< the draws by why they uploaded the rest of their constants (DrawExt.h)
  int m_nFrameSunLights = 0;          //!< r_DisplayInfo: the main view's sun (DLF_SUN) and other lights in this
  int m_nFrameDynLights = 0;          //!< frame (CScene::EndEf3D), 0 again at the end of Update
  ID3D12PipelineState *m_pLastPSO = nullptr;  //!< the pipeline state of the last draw (counted only)
  //! What DrawGeometry set on the command list, while the device's GetStateEpoch is nEpoch: it
  //! leaves out what the draw before set already (the driver's calls are a large part of the CPU's
  //! frame, the viewport and the scissor the most of them after the draws). Zero: not set.
  struct SDrawState
  {
    uint32 nEpoch = 0;
    ID3D12PipelineState *pPSO = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS nFrameCB = 0;
    D3D12_GPU_VIRTUAL_ADDRESS nDrawExt = 0;   //!< b3: the default block stays bound over a run of draws
    D3D12_VERTEX_BUFFER_VIEW VB[5] = {};
    bool bDefaultStream = false;
    D3D_PRIMITIVE_TOPOLOGY eTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VIEWPORT Viewport = {};
    RECT Scissor = {};
    D3D12_INDEX_BUFFER_VIEW IB = {};
  };
  SDrawState m_DrawState;
  int64 m_nLastFrameTicks = 0;        //!< ReportGpuTimes: when the last frame ended (0: timing off)
  double m_fFrameMs = 0;              //!< ReportGpuTimes: the time between frames added up
  int m_nTimedFrames = 0;
  SGpuTimes m_GpuReport;              //!< ReportGpuTimes: the GPU times since its last report
  SFrameStats m_StatsSum;             //!< r_Stats: the frames being added up
  SFrameStats m_Stats;                //!< r_Stats: the last half second's, shown (nFrames 0: none yet)
  double m_fStatsStart = 0;           //!< r_Stats: when m_StatsSum started (ms of the CPU's clock; 0: off)
  double m_fStatsLastFrame = 0;       //!< r_Stats: when the last frame ended
  int m_nStatsDrawnFrame = -1;        //!< r_Stats: the m_nFrameID they were drawn into
  float m_fTopLeftText[2] = {};       //!< r_Stats: the bottom of the text at the top left (DrawText800: the time
                                      //!< demo's lines) in this frame and the last, in the 800 x 600 screen
  //! r_DisplayInfo as the console sets it (TakeDisplayInfo).
  struct SDisplayInfoSink : IConsoleVarSink
  {
    ICVar *pVar = nullptr;
    int nValue = 0;
    bool OnBeforeVarChange(ICVar *pChanged, const char *szNewValue) override;
  };
  SDisplayInfoSink m_DisplayInfo;
  int m_nRecurseLevel = 1;            //!< EFQ_RecurseLevel: 1 for the main view
  int m_nDeviceLost = 0;              //!< EFQ_DeviceLost
  int m_nPolygonMode = R_SOLID_MODE;

  // Camera and matrices
  CCamera m_Camera;
  Matrix44 m_CameraView;              //!< the view of SetCamera
  Matrix44 m_ViewMatrix;              //!< the current modelview (GetModelViewMatrix): m_CameraView and the matrix stack
  Matrix44 m_ProjMatrix;              //!< GetProjectionMatrix
  Matrix44 m_SkyProjMatrix;           //!< the sky box's: m_ProjMatrix without the water clip of the reflection pass
  static constexpr int MATRIX_STACK = 32;
  Matrix44 m_MatrixStack[MATRIX_STACK];
  int m_nMatrixDepth = 0;
  int m_Viewport[4] = {};             //!< x, y, width, height
  bool m_bScissor = false;
  int m_Scissor[4] = {};              //!< SetScissor: x, y, width, height
  Vec3 m_vClearColor = Vec3(0, 0, 0);

  // Render state (Renderer2D.cpp)
  int m_nState = GS_DEPTHWRITE;       //!< GS_*
  int m_nCullMode = R_CULL_BACK;      //!< R_CULL_*
  int m_nCurTexture[2] = { -1, -1 };  //!< SetTexture per TMU, -1 none
  int m_nCurTMU = 0;
  bool m_bTexClamp = false;
  bool m_b2DMode = false;
  float m_fOrthoWidth = 800, m_fOrthoHeight = 600;
  float m_MaterialColor[4] = { 1, 1, 1, 1 };
  byte m_ColorOp[4] = {};
  bool m_bTexMatrix = false;
  float m_TexMatrix[6] = { 1, 0, 0, 0, 1, 0 };  //!< 2x3, TransformTextureMatrix
  bool m_bTexGen = false;
  float m_TexGen[8] = {};             //!< SetTexgen / SetTexgen3D: the u and v planes
  bool m_bFog = false;
  float m_fFogStart = 0, m_fFogEnd = 1;
  float m_FogColor[4] = {};
  float m_WorldColor[4] = { 1, 1, 1, 1 };  //!< EF_SetWorldColor
  bool m_bDepthBias = false;
  bool m_bHeatVision = false;               //!< EF_EnableHeatVision
  bool m_bHeatPass = false;                 //!< the main view's items are drawn in heat vision (DF2_HEAT)
  bool m_bDepthPrepass = false;             //!< d3d12_DepthPrepass: the main view's opaque list into the depth alone (DrawItems)
  bool m_bRayCaptureWalk = false;           //!< the main view's opaque list set up for the scene for rays, not drawn (BuildRayScene)
  std::vector<SRenderItem> m_RayOffscreenItems;   //!< NoteRayOffscreenItems' of the frame m_nRayOffscreenFrame
  std::unordered_set<uint64> m_RayLiveParts;       //!< the PartKeys of the live casters of that frame (d3d12_RTSunShadows: XR_RAY_LIVE)
  int m_nRayOffscreenFrame = -1;
  int m_nRaySurfaceFrame = -2;              //!< the last frame with a draw that traced rays in place of its cube map
  int m_nRayLightFrame = -2;                //!< the last frame with a draw that traced rays towards its lamps
  float m_fDrawHeat = 0;                    //!< the heat of the item being drawn (vHeat.x)
  float m_fLineWidth = 1;

  // Console variables
  static inline int CV_r_vsync = 0;
  static inline int CV_d3d12_LowLatency = 1;       //!< CD3D12Device::WaitFrameLatency
  static inline int CV_r_Quality_BumpMapping = 2;
  static inline int CV_r_WaterReflections = 1;
  static inline int CV_r_WaterRefractions = 0;
  static inline float CV_r_WaterUpdateFactor = 0.01f;     //!< the water reflection is redrawn after this many seconds per metre to the water, at most 0.3 s,
  static inline float CV_r_WaterUpdateDistance = 2;       //!< or when the camera moved this far,
  static inline float CV_r_WaterUpdateDeltaAngle = 5;     //!< or turned by this many degrees
  static inline int CV_r_EnvCMResolution = 2;             //!< the environment cubes' faces are 64 << this texels wide (0 to 2)
  static inline float CV_r_EnvCMupdateInterval = 0.1f;    //!< seconds between two faces of an environment cube
  static inline int CV_r_DisableSfx = 0;
  static inline int CV_r_ResetScreenFx = 0;
  static inline int CV_r_TexResolution = 0;         //!< mip levels dropped from loaded textures
  static inline int CV_r_TexBumpResolution = 0;     //!< the same for bump maps
  static inline int CV_r_TexSkyResolution = 0;
  static inline int CV_r_DetailTextures = 1;        //!< 0: the terrain's detail layers are not drawn
  static inline float CV_r_DetailScale = 8;         //!< metres per repeat of the detail texture
  static inline int CV_r_Parallax = 1;              //!< 1: parallax occlusion mapping by the RayMaster maps' height (raymaster/<texture>_pbr_m.dds; 0: none, the frames before)
  static inline float CV_r_ParallaxDepth = 0.03f;   //!< its depth in the texture's coordinates (a fraction of its side), hollow to bump
  static inline int CV_r_ParallaxMaterials = 1;     //!< 1: the depth times the texture's share by its material (RayMaster/pbr_depth.tsv; 0: the same for all)
  static inline int CV_r_ParallaxFilter = 4;        //!< the march reads the height over this many texels at least and its step (no grazing spikes; 0: at the pixel's)
  static inline int CV_r_PbrNormals = 1;            //!< 1: the RayMaster maps' normals (raymaster/<texture>_pbr_n.dds) where a material has no normal map (0: none)
  static inline int CV_r_PbrRoughness = 1;          //!< 1: the specular materials' highlights by the RayMaster maps' roughness (raymaster/<texture>_pbr_m.dds; 0: the templates')
  static inline int CV_r_TexUpscaled = 1;           //!< 1: the textures' upscaled pictures from RayMaster (<texture>.dds), read at their load (0: the paks' own)
  static inline int CV_r_TexUpscaledLight = 0;      //!< 1: those of the templates that add light too (0: their own pictures, AddsLight in Shader.cpp)
  static inline int CV_r_TexUpscaledSky = 0;        //!< 1: the sky boxes' too (0: their own pictures, DrawSkyItem)
  static inline int CV_r_PbrAO = 1;                 //!< 1: the reflections by rays less where the RayMaster maps' ambient occlusion hides them (0: none)
  static inline int CV_r_VegetationBending = 1;     //!< 1: the plants bend in the wind as the engine asks (Wind.h; 0: still, the frames before)
  static inline int CV_r_Skin = 1;                  //!< 1: the characters' faces and heads lit as skin (Skin.hlsli; 0: as the templates, the frames before)
  static inline float CV_r_SkinRoughness = 0.55f;   //!< the matte skin's perceptual roughness (no gloss in the texture's alpha)
  static inline float CV_r_SkinRoughnessOily = 0.35f; //!< the oily skin's (the gloss at SKIN_GLOSS_OILY: the lips, the nose; the wet rims smoother)
  static inline float CV_r_SkinScatter = 1;         //!< how far the light under the skin reaches past the shadow's line (times SKIN_WRAP; 0: lambert's)
  static inline int CV_r_DrawDistance = 1;          //!< 1: the levels' view distances farther (DrawDistance.h; 0: the game's own, the frames before)
  static inline float CV_r_DetailDistance = 4;      //!< the terrain's detail layers fade out from here to twice this far
  static inline int CV_d3d12_debug = 0;             //!< debug layer, 1 with GPU based validation, 2 without (also XRENDERD3D12_DEBUG); only read at Init
  static inline int CV_d3d12_DRED = 1;              //!< DRED, 1 the page faults and our markers, 2 and every command (XRENDERD3D12_DRED before it); only read at Init
  static inline int CV_d3d12_DredTest = 0;          //!< 1 removes the device, 2 makes a GPU page fault (CD3D12Device::DredTest), then 0
  static inline int CV_d3d12_DumpFrame = 0;         //!< non-zero: the next frame's 3D draws go to XRenderD3D12_frame.txt, then 0
  static inline int CV_d3d12_MemoryDump = 0;        //!< non-zero: the allocator's statistics go to XRenderD3D12_memory.json at the frame's end, then 0
  ICVar *m_pVolumetricFog = nullptr;  //!< r_VolumetricFog, looked up on first use
  ICVar *m_pScopeLens = nullptr;      //!< r_ScopeLens_fx, looked up on first use
  ICVar *m_pNoDrawNear = nullptr;     //!< r_NoDrawNear, looked up on first use
  bool m_bQuitting = false;             //!< QuitWithoutDevice done
  bool m_bLoading = false;              //!< a level loads (PreLoad .. PostLoad)
  ICVar *m_pGetScreenShot = nullptr;    //!< r_GetScreenShot, looked up on first use
  mutable ICVar *m_pHdrRendering = nullptr;  //!< r_HDRRendering, looked up on first use
  static inline int CV_d3d12_WaterDebug = 0;        //!< non-zero: the water shows one term of its colour (Water.hlsl)
  static inline int CV_d3d12_Caustics = 1;          //!< 0: no caustics under the ocean
  static inline float CV_d3d12_WaterGlint = 1;      //!< strength of the sun's glint on water (0: none, as the game)
  static inline float CV_d3d12_WaterGlintRoughness = 0.004f;  //!< the variance of the slopes of the water's ripple finer than its wave texture (the glint's)
  static inline int CV_d3d12_WaterGlintSky = 1;     //!< 1: the glint only where the sky box shows a sun towards it (Water.hlsl's GlintSkyShare)
  static inline float CV_d3d12_WaterCrestLight = 1;  //!< strength of the sun's light through the waves' crests (0: none, as the game)
  static inline int CV_d3d12_WaterFFT = 1;          //!< 1: the FFT ocean's waves (OceanFFT.cpp); 0: the static wave texture, as before
  static inline float CV_d3d12_WaterWind = 3.5f;    //!< m/s: the wind of the FFT ocean's sea (its waves' lengths, directions, speeds)
  static inline float CV_d3d12_WaterSlope = 0.0446f;  //!< the FFT waves' slopes' RMS along an axis at the default bump amounts (the old texture's; 0: the wind sea's own)
  static inline float CV_d3d12_WaterChop = 2.5f;    //!< the FFT waves' horizontal displacement, Tessendorf's lambda (sharp crests; 0: none)
  static inline float CV_d3d12_WaterFoam = 1;       //!< the FFT ocean's foam: whitecaps, waves breaking on the shore (0: none, the frames before)
  static inline float CV_d3d12_WaterWhitecapWind = 4;  //!< m/s: no whitecaps below this wind (OceanSpectrum::WHITECAP_ONSET; 0: at any wind)
  static inline float CV_d3d12_WaterFoamTerrain = 0.2f; //!< m: the foam's floor within this of the level's terrain heights takes them (0: the floor as drawn)
  static inline int CV_d3d12_WaterFoamFar = 1;      //!< 1: no shore's foam where nothing is drawn behind the water or the floor lies off the level's terrain (0: the frames before)
  static inline int CV_d3d12_WaterFoamPonds = 1;    //!< 1: no ocean's foam (whitecaps, shore, surf) on the ponds the level's terrain cuts off from the sea (WaterBodies.h; 0: the frames before)
  static inline float CV_d3d12_WaterSurf = 0.8f;    //!< m: the height of the swell breaking on the ocean's shores, its surf's foam (0: none)
  static inline float CV_d3d12_WaterSurfNight = 0.3f; //!< the share of the surf's foam shown under a moon (the sun's light up to 0.36: Steam's night; 1: as by day)
  static inline float CV_d3d12_WaterPondRipple = 0.05f; //!< the slopes' RMS of the original's ripple on the ponds cut off from the sea, in place of the FFT waves (0: the waves)
  static inline int CV_d3d12_WaterCaustics = 1;     //!< the caustics on the sea floor of the FFT ocean's waves (0: the static texture, the frames before)
  static inline int CV_d3d12_WaterVolume = 1;       //!< the light in the ocean's water: attenuation by channel, scattering, Snell's window (0: the fog volume's fog, the frames before)
  static inline int CV_d3d12_WaterWakes = 1;        //!< the wakes of the bodies moving through the ocean, their foam (Wake.cpp; 0: none, the frames before)
  static inline int CV_d3d12_WaterGeometry = 1;     //!< the ocean's grid raised to the waves in place of the game's flat disc (OceanGrid.cpp; 0: the disc, the frames before)
  static inline int CV_d3d12_WaterSkipUnseen = 1;   //!< 1: an ocean the scene hides has its waves made one frame in 8 (UpdateOcean; 0: every frame)
  static inline int CV_d3d12_WaterDeferred = 1;     //!< the grid's depth first, then its water shaded once a pixel over the view (DrawOceanGrid; 0: the grid shaded as drawn)
  static inline int CV_d3d12_WaterUnder = 1;        //!< the view from under the ocean's surface: the light in its water, the sun's shafts (Underwater.cpp; 0: the fog volume's fog, the frames before)
  static inline int CV_d3d12_WaterUnderShare = 1;   //!< under the ocean's surface the sun's light at one point of each pixel's ray, the 4 x 4 window round a pixel its ray's segments, the segments' weights in closed form (Underwater.cpp; 0: four points a pixel shared by its quad, the frames before)
  static inline float CV_d3d12_WaterUnderAdapt = 1;  //!< under the ocean's surface the eye's white balance: the light at the camera's depth taken towards the light at the surface by this much, 0 to 1 (UnderBalance; 0: none, the frames before)
  static inline float CV_d3d12_WaterUnderExposure = 1;  //!< under the ocean's surface the eye's exposure: this many EV more than above it, over the first half metre (UnderBalance; 0: none, the frames before)
  static inline int CV_d3d12_WaterUnderLine = 1;    //!< a camera over the ocean's level whose near plane dips under it: the light in the water where the near plane clips the surface away (Underwater.cpp's m_bUnderLine; 0: the floor there unfogged, the frames before)
  static inline int CV_d3d12_WaterUnderClear = 1;   //!< under the ocean's surface the light its water scatters from the scene's sun and sky, its scattering the attenuation less pure water's absorption; the surface beyond Snell's window the water below's light (Underwater.hlsli's UnderClearSource; 0: twice the fog volume's colour, the frames before)
  static inline int CV_d3d12_GpuTimes = 0;          //!< N: the GPU time of the frame's sections to the log every N frames
  static inline int CV_d3d12_FrameLog = 0;          //!< 1: a line per frame to XRenderD3D12_frames.txt (LogFrame), 2 with the engine's profilers
  static inline int CV_d3d12_BarrierBatch = 1;      //!< CD3D12Device::SetBarrierMode: 1 the frame's barriers in batches, 2 also at each GPU section, 0 each at once
  static inline int CV_d3d12_BarrierCheck = 0;      //!< 1: the transitions' befores checked, the problems logged
  static inline int CV_d3d12_DrawExt = 1;           //!< 1: a draw uploads the rest of its constants (b3) only when it reads other bytes than the default block's (DrawExt.h); 0 every draw
  static inline int CV_d3d12_CpuSamples = 0;        //!< N: the render thread's stack every N microseconds, to XRenderD3D12_samples.txt at 0 (CpuSampler)
  static inline int CV_r_Stats = 0;                 //!< the statistics on the screen: 1 the GPU time of the passes, 2 also the memory
  static inline float CV_d3d12_WaterReflectionScale = 0.5f;   //!< size of the water reflection, a fraction of the screen's
  static inline float CV_d3d12_WaterReflectionBlur = 0.1f; //!< how much the ripple finer than a pixel blurs the water's reflection (0: none)
  static inline int CV_d3d12_WaterReflectionFlags = DLD_TERRAIN | DLD_TERRAIN_FULLRES | DLD_STATIC_OBJECTS | DLD_FAR_SPRITES;   //!< what the water reflects (EDrawLowDetailFlags)
  static inline int CV_d3d12_SpriteRes = 128;             //!< size of the far vegetation sprites' textures (made at the level load)
  static inline float CV_d3d12_SpriteBlend = 0.2f;        //!< the part of the 15 degrees between the far vegetation sprites' pictures they are blended over (0: the original's change at once)
  static inline int CV_d3d12_SpriteDistFactor = 1;        //!< 1: the far vegetation sprites' distances times the object manager's factor, as the original's (they end at 304 m, not 400, on River)
  static inline int CV_d3d12_Shadows = 1;                 //!< 0: no shadow maps
  static inline int CV_d3d12_ShadowMapSize = 1024;        //!< size of the shadow maps (0: the engine's, 512)
  static inline int CV_d3d12_ShadowDebug = 0;             //!< non-zero: the shadow maps of the frame are shown
  static inline int CV_d3d12_PixelLighting = 1;           //!< 1: every lit material is lit per pixel, the light mapped ones by the dynamic lights too (DrawLeafItem)
  static inline int CV_d3d12_LightmapDot3 = 1;            //!< 1: a dot3 light map's N'.D mixed towards 1 by the light map's alpha, as the original's shaders (0: N'.D alone)
  static inline int CV_d3d12_LightmapSpecular = 1;        //!< 1: the specular bump templates over a dot3 light map get the highlights of the lamps baked into it (AddLightmapLamps)
  static inline int CV_d3d12_NormalMapHeight = 1;         //!< 1: a height map in a material's EFTT_NORMALMAP is added to its EFTT_BUMP normal map (CShaderManager::LoadNormalMap)
  static inline int CV_d3d12_MuzzleFlashAuto = 1;         //!< 1: TemplMuzzleFlash_Auto as the original's shader: twice the texture, faded out seen edge on (SDrawConstants::vEdgeFade)
  static inline int CV_d3d12_LightColorScale = 1;         //!< 1: a bump template's light per pixel times the material's colour scaled down by its largest channel above 1 (SFrameConstants::vLightmap.y)
  static inline int CV_d3d12_ProjectorSpecular = 1;       //!< 1: a projector's pass over a light-mapped specular bump template has its highlight (DrawLeafItem)
  static inline int CV_d3d12_LightImages = 1;             //!< 1: a light image's FT2_REPLICATETOALLSIDES (its picture on all six faces) and FT2_CHECKFORALLSEQUENCES (its frames in turn, CTexture::SequenceFrame)
  static inline int CV_d3d12_RenderMode = 1;              //!< 1: the menu's render mode (r_RenderMode, r_Glare) over the scene (DrawRenderMode); 0: none
  static inline int CV_d3d12_RenderModeOutdoor = 1;       //!< 1: the render modes' glare from their indoor constants to their outdoor ones (RenderModeOutdoor.h); 0: indoor
  static inline int CV_d3d12_ShadowCascades = 4;          //!< the sun's cascaded shadow maps: how many (0: none)
  static inline float CV_d3d12_ShadowDistance = 120;      //!< how far they reach from the camera (m)
  static inline int CV_d3d12_ShadowCascadeSize = 2048;    //!< the size of their maps
  static inline int CV_d3d12_CascadeInstancing = 1;       //!< 1: a caster of the full set drawn once into all the slices it reaches (DrawCascadeItems)
  static inline int CV_d3d12_CascadeCull = 1;             //!< without rays: 1 the casters' parts no slice takes left out in AddEf, 2 also the camera towards the sun shortened
  static inline int CV_d3d12_CascadeBehind = 1;          //!< 1: with the sun behind the view a second camera away from the sun gives the casters beside it
  static inline int CV_d3d12_StaticCasters = 1;           //!< 1: the static casters of the full set (the vegetation that casts) in the live set too (the terrain's shadows)
  static inline int CV_d3d12_DepthPrepass = 1;            //!< 1: the main view's opaque surfaces into the depth buffer before the opaque list (DrawItems)
  static inline float CV_d3d12_ShadowSoftness = 0.05f;    //!< the radius of their filter (m)
  static inline int CV_d3d12_UpscaleMode = 0;             //!< EUpscaleMode of the upscaler (d3d12_Upscaler, a string)
  static inline float CV_d3d12_UpscaleSharpness = 0.5f;   //!< the upscaler's sharpening, 0 (none) to 1
  static inline int CV_d3d12_UpscaleDebug = 0;            //!< non-zero: the upscaler's debug view
  static inline int CV_d3d12_UpscaleVersion = 0;          //!< the upscaler's major version (FSR 3 or 4), 0 its own choice
  static inline int CV_d3d12_CutReset = 1;                //!< 1: at a cut of the main view's camera (CameraCut.h) the histories of the screen start again
  static inline int CV_d3d12_BeachShadow = 1;             //!< 1: the beach's foam strips in the sun's shadow as the terrain under them (0: lit in it, the frames before)
  static inline int CV_d3d12_BeachResearch = 1;           //!< 1: the beach of TerrainWaterBeachResearch drawn as the original's (0: not drawn, the frames before)
  static inline int CV_d3d12_WaterVolumeColor = 1;        //!< 1: a WaterVolume material's water the scene behind times its diffuse colour, as the original's (0: the frames before)
  static inline int CV_d3d12_BlendSortObject = 1;         //!< 1: the blended list far to near by the objects' origins, as the original (0: by each part's centre, the frames before)
  static inline int CV_d3d12_VolumetricLightCover = 1;    //!< 1: the blended draws by the camera cover the volumetric light behind them (Volumetric.cpp; 0: the frames before)
  static inline int CV_d3d12_FogVolumeDepth = 0;          //!< 1: the floor seen through a water volume's surface in at least the fog of its depth there (FogVolume.h; 0: the original's look)
  static inline int CV_d3d12_UnderwaterBodies = 1;        //!< 1: the characters under the ocean (the fish) drawn last without the depth: the water looks past them (UnderwaterBody.h; 0: the frames before)
  static inline int CV_d3d12_SpriteSort = 2;              //!< 2: the particles back to front among the blended objects, 1: in one block before them, 0: that in the engine's order (SpriteOrder.h)
  static inline int CV_d3d12_DecalAddOpacity = 1;         //!< 1: TemplDecalAdd with a material opacity below 1 blended by its alpha times it (Draw3D.cpp; 0: added, the frames before)
  static inline int CV_d3d12_UpscaleReactive = 1;         //!< 1: FSR 3.1 gets the blended surfaces as its reactive mask (Reactive.cpp; 0: none)
  static inline int CV_d3d12_UpscaleHdr = 1;              //!< with r_HDRRendering: 1 the upscaler gets the scene's light, tone mapped after it; 0 the
                                            //!< scene tone mapped at the render size (as up to step 259)
  static inline int CV_d3d12_AAQuality = 2;               //!< the anti-aliasing's (d3d12_AA, a string) quality, 0 (low) to 3 (ultra)
  static inline int CV_d3d12_AADebug = 0;                 //!< 1: the anti-aliasing's view of the edges
  static inline int CV_d3d12_AlphaToCoverage = 1;         //!< with MSAA, 1: the alpha-tested draws' edges by the samples their alpha covers
  static inline int CV_d3d12_FadeBlend = 1;               //!< 1: the objects fading in or out by their distance blended by their alpha (SRenderItem::bFade; 0: opaque, the frames before)
  static inline int CV_d3d12_PTFadeBlend = 1;             //!< 1: with the path tracer those objects blended as well, after the trace with the raster's light (0: whole in its G-buffer, the frames before)
  static inline int CV_d3d12_SkyFogBand = 1;              //!< 1: the fog over the sky box's lower part with a near fog (SkyFogBand.h; DrawSkyItem, the water's sky; 0: the bare box, the frames before)
                                            //!< (sharpened to the test's edge, Draw.cpp's DrawGeometry); 0 the test, a step
  static inline int CV_d3d12_AOQuality = 2;               //!< the ambient occlusion's (d3d12_AO, a string) quality, 0 to 3
  static inline float CV_d3d12_AORadius = 1;              //!< its radius (m)
  static inline float CV_d3d12_AOStrength = 1;            //!< the exponent of its visibility
  static inline int CV_d3d12_AODenoise = 2;               //!< its denoise passes (XeGTAO) or blur passes (CACAO)
  static inline int CV_d3d12_AOApply = 1;                 //!< 0: it multiplies the whole picture, 1: it takes away the ambient light alone
  static inline float CV_d3d12_AOBakedShare = 0.5f;       //!< the ambient light's share of a baked light without the terrain's shadows to take it from
  static inline int CV_d3d12_AODebug = 0;                 //!< 1: its factor in grey; 2: the ambient light, 3: the light taken (d3d12_AOApply 1)
  static inline int CV_d3d12_RTDebug = 0;                 //!< the scene for rays from the main camera (XR_RAY_DEBUG_*, Shaders/RayConstants.h)
  static inline int CV_d3d12_RTDebugSky = 1;              //!< 0: d3d12_RTDebug's rays leave out the pieces of the sky (XR_RAY_SKY)
  static inline float CV_d3d12_RTDistance = 150;          //!< the rays' length (m)
  static inline int CV_d3d12_RTMemory = 384;              //!< the static BLAS' memory (MB) beyond which the least recently used go
  static inline int CV_d3d12_RTMask = 31;                 //!< the kinds of instances the rays see (XR_RAY_* bits)
  static inline int CV_d3d12_RTShadows = 1;               //!< the sun's shadow at the hits (a ray towards it, RayShade.hlsli)
  static inline int CV_d3d12_RTAsync = 1;                 //!< the ray scene's builds on the compute queue beside the frame
  static inline int CV_d3d12_RTOffscreen = 1;             //!< what is out of the main view in the scene for rays: 1 for the effects that need it, 2 always
  static inline int CV_d3d12_RTReflections = 0;           //!< the water's reflection by rays: 1 in place of the screen space one, 2 where it misses
  static inline int CV_d3d12_RTReflectionSurfaces = 1;    //!< with d3d12_RTReflections, the cube maps' reflections by rays (XR_RAY_REFL); 2 tinted
  static inline int CV_d3d12_RTPbrReflections = 1;        //!< with them, the metals' and smooth materials' reflections by rays (the RayMaster maps)
  static inline float CV_d3d12_RTPbrMetalDiffuse = 0.5f;  //!< the share of its diffuse light a metal keeps beside its reflection by rays
  static inline int CV_d3d12_RTPbrScreen = 1;             //!< their hits' light from the last frame's picture where it saw them (m_ReflCopy)
  static inline int CV_d3d12_RTPbrQuad = 0;               //!< their rays one for each 2 x 2 pixels (nRaySun.z bit 26)
  static inline int CV_d3d12_RTSunShadows = 0;            //!< the sun's shadow by rays in place of the cascades' (RaySun.cpp)
  static inline int CV_d3d12_RTLightShadows = 0;          //!< the lamps' shadows by rays (XR_RAY_LIGHT); 2 the light they take away red
  static inline int CV_d3d12_RTLightShadowsMax = 4;       //!< the lamps a pixel traces rays towards
  static inline int CV_d3d12_RTLightBehind = 1;           //!< with them the scene for rays has what is around the camera (UpdateRayBehind)
  static inline float CV_d3d12_RTLightShadowGap = 0.1f;   //!< how far short of a lamp its rays end (m): not its own fitting
  static inline int CV_d3d12_RTLampRays = 4;             //!< with d3d12_RTLampSize, the rays a pixel traces towards points of a lamp's disc (1, 2, 4, 8; nRaySun.z bits 22-23)
  static inline float CV_d3d12_RTLampSize = 0.05f;        //!< the lamps' radius as a share of their light's for their rays (vLightmap.w, LampTarget): soft shadows (0 a point, the frames before)
  static inline float CV_d3d12_RTProjectorShadowGap = 0.5f; //!< how far short of a projector its rays end, at least the gap above (m): its picture draws its shade
  static inline int CV_d3d12_RTFaceNormal = 1;            //!< the side the main view's rays start from by 1 / w's plane (RayFace.hlsli; nRaySun.z bit 20),
                                            //!< and towards a lamp by the vertices' normal where the face is turned from it (bit 21; 2: not)
  static inline float CV_d3d12_RTSunAngle = 0.53f;        //!< the sun's disc, degrees across (the soft edges of its shadow)
  static inline int CV_d3d12_RTSunDenoise = 1;            //!< the sun's shadow by rays blended over the frames and its soft edges filtered
  static inline int CV_d3d12_RTSunCrease = 1;             //!< its rays from a crease's pixel off its own face and from 0 m (RaySun.hlsl)
  static inline int CV_d3d12_RTGI = 0;                    //!< the ambient light by rays, a bounce (RayAO.cpp): 1 a ray for each 2 x 2 pixels, 2 a pixel
  static inline float CV_d3d12_RTGIDistance = 4.0f;       //!< how far its rays look (m)
  static inline float CV_d3d12_RTGIBounce = 1.0f;         //!< how much light what they find gives back (0: it only occludes)
  static inline int CV_d3d12_PathTracing = 0;             //!< the main view's lighting by paths (PathTrace.cpp): 1 in real time, 2 the reference
  static inline int CV_d3d12_PTFillLights = 0;            //!< with d3d12_PathTracing, the characters' fill lights (DLF_AMBIENT_LIGHT) among its lights
  static inline float CV_d3d12_PTLightDistance = 60.0f;   //!< the path tracer's lights within this distance of the camera (to their sphere, m)
  static inline float CV_d3d12_PTSun = 1.0f;              //!< the path tracer's sun: times HdrDecode(2 * its colour) (Shaders/PathShade.hlsli)
  static inline float CV_d3d12_PTLamps = 1.0f;            //!< its lamps
  static inline float CV_d3d12_PTBakedFalloff = 0.0f;     //!< the falloff of its lamps baked into the light maps: 0 the raster's dynamic light's,
                                            //!< > 0 the light maps' (1 - d / r) to that power over the whole radius
  static inline float CV_d3d12_PTLampSize = 0.05f;        //!< its lamps' radius as a share of their light's: soft shadows (RayShade.hlsli LampTarget; 0 a point)
  static inline int CV_d3d12_PTDecalLight = 1;            //!< a draw lit by its light map after it: the paths' light of the surface under it in the raster's ratio (SetPathDecalLight; 0 the raster's)
  static inline int CV_d3d12_PTVegetationGain = 1;       //!< with d3d12_PathTracing the vegetation's draws the paths do not light take the light its colours had lit, on the mean (Geometry::UnlitVegetationGain; 0: unlit, the frames before)
  static inline int CV_d3d12_PTShadeFloor = 1;            //!< with d3d12_PathTracing where the sun is hidden no darker than the raster's shade (PathGBuffer.hlsli's PathShadeFloor; 0: the paths' light alone, the frames before)
  static inline int CV_d3d12_PTLeafLight = 1;             //!< with d3d12_PathTracing the leaves lit no darker than the raster's bake lights them (Geometry::UnlitVegetationLight, General.hlsl, PathComposite.hlsl; 0: the sun and the paths alone, the frames before)
  static inline int CV_d3d12_PTFaceNormal = 1;            //!< with d3d12_PathTracing the G-buffer's side of a triangle (a trunk's normal) from 1 / w's plane, normalised (PathGBuffer.hlsli's PathFace; 0: the world positions' differences, the frames before)
  static inline int CV_d3d12_PTSkyPieces = 1;             //!< with d3d12_PathTracing its rays pass the pieces of the sky (XR_RAY_SKY: Training's bunker's windows), a path that reaches one has left the scene (0: they glow with their picture, the frames before)
  static inline int CV_d3d12_PTWaterPlants = 1;           //!< with d3d12_PathTracing the water plants fading in or out blended after the water, as without it (PathTestsFadingPlant; 0: alpha tested among the opaque surfaces, the frames before)
  static inline float CV_d3d12_PTLightMaps = 1.0f;        //!< indoors, the light the light maps give beyond its lamps (times; 0: none)
  static inline float CV_d3d12_PTEmission = 1.0f;         //!< what glows
  static inline float CV_d3d12_PTTerrainDelight = 2.0f;   //!< the light baked into the terrain's texture: lit over shadowed (<= 1: none taken off)
  static inline int CV_d3d12_PTDebug = 0;                 //!< the path tracer's G-buffer over the picture: 1 albedo, 2 normal, 3 fog, 4 material,
                                            //!< 5 the paths' light, 6 one frame's paths, 7 the sun's visibility, 8 the ambient light,
                                            //!< 9 the highlights' colour, 10 the highlights, 11 the radiance cache
  static inline float CV_d3d12_PTSky = 1.0f;              //!< the path tracer's sky: times the outdoor ambient (as light)
  static inline int CV_d3d12_PTCache = 1;                 //!< its radiance cache in real time (all the light at its last bounce's hit)
  static inline float CV_d3d12_PTBehind = 40;             //!< how far what is behind the camera is in its scene for rays (m, UpdateRayBehind)
  static inline int CV_d3d12_PTCheckerboard = 1;          //!< the paths of half the pixels each frame, the others from their neighbours
  static inline int CV_d3d12_PTAlias = 1;                 //!< targets that live in turns within a frame share their memory (UpdatePathKernels)
  static inline int CV_d3d12_PTSunHistory = 64;           //!< the frames the sun's shadow by rays holds at most with it (RaySun)
  static inline int CV_d3d12_PTBounces = 1;               //!< its bounces in real time
  static inline int CV_d3d12_PTReferenceBounces = 8;      //!< and in the reference (d3d12_PathTracing 2)
  static inline float CV_d3d12_PTAmbient = 1.0f;          //!< the game's ambient light its paths fill in with (times)
  static inline float CV_d3d12_PTAmbientRange = 2.0f;     //!< beyond this a ray brings it (m)
  static inline float CV_d3d12_PTSpecular = 1.0f;         //!< the highlights of the sun and the lamps (times; 0 none)
  ICVar *m_pPTDenoiserVar = nullptr;        //!< d3d12_PTDenoiser (nrd, simple, none)
  static inline int CV_d3d12_ToneMap = 4;                 //!< the HDR pipeline's tone map: 0 clamp, 1 soft shoulder, 2 ACES fitted, 3 AgX, 4 neutral
  static inline float CV_d3d12_ToneMapKnee = 0.85f;       //!< where the soft shoulder and the neutral one start (a display value)
  static inline float CV_d3d12_ToneMapDesaturation = 3.0f;  //!< the neutral tone map: how fast the light far above white goes per channel
  static inline float CV_d3d12_ToneMapToe = 0.02f;          //!< ACES: the soft toe's end (HdrToneMap.hlsli's AcesToe); 0 the fit as it is
  static inline float CV_d3d12_Exposure = 0;              //!< the exposure's compensation, EV
  static inline int CV_d3d12_AutoExposure = 1;            //!< 0: the exposure is 2^d3d12_Exposure alone
  static inline float CV_d3d12_ExposureMin = 0;           //!< the automatic exposure's range, EV
  static inline float CV_d3d12_ExposureMax = 1.5f;
  static inline float CV_d3d12_ExposureSpeed = 1.5f;      //!< its adaptation rate per second (twice that towards a brighter scene)
  static inline int CV_d3d12_ExposureMeter = 1;           //!< 0: the mean log2 luminance (centre weighted); 1: by a histogram (HdrExposure.hlsli)
  static inline float CV_d3d12_ExposureLow = 0.05f;       //!< d3d12_ExposureMeter 1: the window of the mean, shares of the samples by their light
  static inline float CV_d3d12_ExposureHigh = 0.95f;
  static inline float CV_d3d12_ExposureHighlights = 0.9f; //!< ... the sky's percentile (its brightest channel) kept at the tone map's knee; 0: none
  static inline float CV_d3d12_Bloom = 0.5f;              //!< the bloom's strength (0: none)
  static inline float CV_d3d12_BloomThreshold = 1;        //!< the light above which it blooms (exposed, linear)
  static inline int CV_d3d12_Dither = 1;                  //!< the resolve's rounding to 8 bits dithered (Dither.hlsli)
  static inline int CV_d3d12_HDRDebug = 0;                //!< 1: the luminance in EV bands, 2: the bloom alone, 3: the sky mask
  static inline float CV_d3d12_HDRSun = 8;                //!< the light of the sun's flare in HDR, times the game's
  static inline float CV_d3d12_HDRSky = 2;                //!< the light of the sky towards the sun in HDR, times the game's
  static inline float CV_d3d12_HDRSkyAngle = 4;           //!< the angle from the sun where it is half way (degrees; 0: the lobe up to step 257, half way at 11.9)
  static inline float CV_d3d12_HDRGlow = 3;               //!< the light of what glows in HDR, times the game's
  static inline float CV_d3d12_HDRGlowHue = 1.0f;         //!< a lamp's glow and corona: their brightest channel at most this (the hue kept); 0 off
  static inline int CV_d3d12_HDRSkyPieces = 1;            //!< a piece of the sky (CTexture::m_bSky) with a glow map in HDR: not made brighter, its light at most the game's white (0: as a lamp's glow)
  static inline int CV_d3d12_HDROutput = 0;               //!< the output to the display: 0 SDR, 1 HDR10, 2 scRGB (HdrOutput.cpp)
  static inline float CV_d3d12_HDRPaperWhite = 0;         //!< its paper white in nits (0: Windows' SDR white level of the display)
  static inline float CV_d3d12_HDRPeak = 0;               //!< its peak in nits (0: the display's)
  static inline float CV_d3d12_HDRHighlights = 2;         //!< the light (in the game's whites) from which its tone map goes on to the peak, the SDR picture's up to white (at most 1: from the knee, as up to step 257)
  static inline float CV_d3d12_HDRFrameAverage = 1;       //!< the most average light of a frame, times the display's full frame light (0: no limit)
  static inline float CV_d3d12_HDRFullFrame = 0;          //!< the display's full frame light in nits (0: the display's)
  static inline int CV_d3d12_HDROutputDebug = 0;          //!< 1: the highlight mask, 2: test patches, 3: the menu's HDR page's test (d3d12_HDROutputTestRect)
  static inline int CV_d3d12_DisplayHDR = 0;              //!< 1: the HDR statistics' panel (HdrStats.cpp, Stats.cpp)
  static inline int CV_d3d12_HDRLog = 0;                  //!< 1: a line of them per frame to XRenderD3D12_hdr.txt
  static inline float CV_d3d12_Saturation = 1;            //!< the colour grading (ColorGrading.cpp): 1, 1, 0, 0 neutral
  static inline float CV_d3d12_Contrast = 1;
  static inline float CV_d3d12_Temperature = 0;
  static inline float CV_d3d12_Tint = 0;
  static inline float CV_d3d12_ColorLutAmount = 1;        //!< how much of the .cube file d3d12_ColorLut (a string) is mixed in
  static inline int CV_d3d12_VolumetricLight = 1;         //!< the volumetric light (Volumetric.cpp): 0 off, 1 on
  static inline float CV_d3d12_VolumetricLightDensity = 0.002f;    //!< the air's extinction (1 / m)
  static inline float CV_d3d12_VolumetricLightSun = 1;    //!< the sun's light it scatters, times the sun's
  static inline float CV_d3d12_VolumetricLightAmbient = 1;         //!< the light from all round it scatters, times the fog's colour (without the shafts)
  static inline float CV_d3d12_VolumetricLightShafts = 4;          //!< the shafts alone: the radius of the air around (m; 0 all the air)
  static inline float CV_d3d12_VolumetricLightShaftsSun = 16;      //!< the shafts: the sun's light scattered, times d3d12_VolumetricLightSun
  static inline float CV_d3d12_VolumetricLightShaftsPower = 3;     //!< the shafts: the power of the part of the air around in shadow
  static inline float CV_d3d12_VolumetricLightAnisotropy = 0.3f;   //!< the phase's g: 0 the same all round, towards 1 forwards
  static inline float CV_d3d12_VolumetricLightDistance = 60;       //!< the far end of its froxels (m)
  static inline float CV_d3d12_VolumetricLightHeight = 40;         //!< the height above the water over which the air thins to half (0: the same everywhere)
  static inline int CV_d3d12_VolumetricLightRays = 1;     //!< 1: with the sun's shadow by rays or the path tracer, its sun by rays, indoors too (WantsVolumetricRays)
  static inline float CV_d3d12_VolumetricLightIndoors = 2.5f;      //!< with the sun by rays: the air's density indoors times this (a closed room's dust)
  static inline float CV_d3d12_FoliageTranslucency = 1.5f;  //!< the sun through the leaves and the grass (DF2_FOLIAGE): its strength, 0 off
  static inline float CV_d3d12_FoliageTranslucencyPower = 4;       //!< the power of the cosine of the angle between the view and the sun
  static inline float CV_d3d12_FoliageTranslucencyDistance = 60;   //!< where it ends (m), all of it up to half of that
};

extern CD3D12Renderer *g_pRenderer;

//! A half float (IEEE 754 binary16) as a float (Hdr.cpp).
float HalfToFloat(uint16 h);
