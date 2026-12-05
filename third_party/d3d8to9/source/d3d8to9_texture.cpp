/**
 * Copyright (C) 2015 Patrick Mours. All rights reserved.
 * License: https://github.com/crosire/d3d8to9#license
 */

#include "d3d8to9.hpp"

Direct3DTexture8::Direct3DTexture8(Direct3DDevice8 *Device, IDirect3DTexture9 *ProxyInterface) :
	Device(Device), ProxyInterface(ProxyInterface)
{
	Device->ProxyAddressLookupTable->SaveAddress(this, ProxyInterface);
}
Direct3DTexture8::~Direct3DTexture8()
{
}

HRESULT STDMETHODCALLTYPE Direct3DTexture8::QueryInterface(REFIID riid, void **ppvObj)
{
	if (ppvObj == nullptr)
		return E_POINTER;

	if (riid == __uuidof(IDirect3DTexture8) ||
		riid == __uuidof(IUnknown) ||
		riid == __uuidof(IDirect3DResource8) ||
		riid == __uuidof(IDirect3DBaseTexture8))
	{
		AddRef();
		*ppvObj = static_cast<IDirect3DTexture8 *>(this);

		return S_OK;
	}

	const HRESULT hr = ProxyInterface->QueryInterface(ConvertREFIID(riid), ppvObj);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppvObj, Device);

	return hr;
}
ULONG STDMETHODCALLTYPE Direct3DTexture8::AddRef()
{
	return ProxyInterface->AddRef();
}
ULONG STDMETHODCALLTYPE Direct3DTexture8::Release()
{
	return ProxyInterface->Release();
}

HRESULT STDMETHODCALLTYPE Direct3DTexture8::GetDevice(IDirect3DDevice8 **ppDevice)
{
	if (ppDevice == nullptr)
		return D3DERR_INVALIDCALL;

	Device->AddRef();
	*ppDevice = Device;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData, DWORD Flags)
{
	return ProxyInterface->SetPrivateData(refguid, pData, SizeOfData, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData)
{
	return ProxyInterface->GetPrivateData(refguid, pData, pSizeOfData);
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::FreePrivateData(REFGUID refguid)
{
	return ProxyInterface->FreePrivateData(refguid);
}
DWORD STDMETHODCALLTYPE Direct3DTexture8::SetPriority(DWORD PriorityNew)
{
	return ProxyInterface->SetPriority(PriorityNew);
}
DWORD STDMETHODCALLTYPE Direct3DTexture8::GetPriority()
{
	return ProxyInterface->GetPriority();
}
void STDMETHODCALLTYPE Direct3DTexture8::PreLoad()
{
	ProxyInterface->PreLoad();
}
D3DRESOURCETYPE STDMETHODCALLTYPE Direct3DTexture8::GetType()
{
	return D3DRTYPE_TEXTURE;
}

DWORD STDMETHODCALLTYPE Direct3DTexture8::SetLOD(DWORD LODNew)
{
	return ProxyInterface->SetLOD(LODNew);
}
DWORD STDMETHODCALLTYPE Direct3DTexture8::GetLOD()
{
	return ProxyInterface->GetLOD();
}
DWORD STDMETHODCALLTYPE Direct3DTexture8::GetLevelCount()
{
	return ProxyInterface->GetLevelCount();
}

HRESULT STDMETHODCALLTYPE Direct3DTexture8::GetLevelDesc(UINT Level, D3DSURFACE_DESC8 *pDesc)
{
	if (pDesc == nullptr)
		return D3DERR_INVALIDCALL;

	D3DSURFACE_DESC SurfaceDesc;

	const HRESULT hr = ProxyInterface->GetLevelDesc(Level, &SurfaceDesc);
	if (FAILED(hr))
		return hr;

	ConvertSurfaceDesc(SurfaceDesc, *pDesc);
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		pDesc->Pool = D3DPOOL_MANAGED;     // RCVR: what the game asked for

	// RCVR: one of the game's render targets made bigger with the Headset resolution picture (rcvr_ex.h): the size the
	// game asked for
	RcvrScaledMark Mark;
	UINT ScaledW = 0, ScaledH = 0;
	if (Level == 0 && g_rcvrVbb.bb != nullptr && RcvrScaledMarkOf(ProxyInterface, Mark) && Mark.w == SurfaceDesc.Width && Mark.h == SurfaceDesc.Height &&
		RcvrScaledSize(Mark.gw, Mark.gh, ScaledW, ScaledH) && ScaledW == Mark.w && ScaledH == Mark.h)
	{
		const UINT64 Full = (UINT64)pDesc->Width * pDesc->Height;
		if (Full != 0)
			pDesc->Size = (UINT)((UINT64)pDesc->Size * Mark.gw * Mark.gh / Full);
		pDesc->Width = Mark.gw;
		pDesc->Height = Mark.gh;
	}

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::GetSurfaceLevel(UINT Level, IDirect3DSurface8 **ppSurfaceLevel)
{
	if (ppSurfaceLevel == nullptr)
		return D3DERR_INVALIDCALL;

	*ppSurfaceLevel = nullptr;

	IDirect3DSurface9 *SurfaceInterface = nullptr;

	const HRESULT hr = ProxyInterface->GetSurfaceLevel(Level, &SurfaceInterface);
	if (FAILED(hr))
		return hr;

	*ppSurfaceLevel = Device->ProxyAddressLookupTable->FindAddress<Direct3DSurface8>(SurfaceInterface);

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::LockRect(UINT Level, D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags)
{
	// RCVR: a stand-in for a managed texture - lock its system-memory twin (uploaded when unlocked)
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		const LONGLONG t0 = RcvrTicks();
		const HRESULT hr = static_cast<IDirect3DTexture9 *>(h->twin)->LockRect(Level, pLockedRect, pRect, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_NO_DIRTY_UPDATE));
		g_rcvrEx.lockTicks += RcvrTicks() - t0;     // (the hitch log: a lock can wait for the GPU's upload from this copy)
		if (SUCCEEDED(hr) && Level < 16)
		{
			RcvrLockState[Level] = (BYTE)(((Flags & D3DLOCK_READONLY) ? 0 : 1) | (pRect ? 2 : 0));
			if (pRect) RcvrLockRect[Level] = *pRect;
		}
		return hr;
	}
	return ProxyInterface->LockRect(Level, pLockedRect, pRect, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::UnlockRect(UINT Level)
{
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		IDirect3DTexture9 *Twin = static_cast<IDirect3DTexture9 *>(h->twin);
		const HRESULT hr = Twin->UnlockRect(Level);
		const BYTE st = Level < 16 ? RcvrLockState[Level] : 1;
		if (Level < 16) RcvrLockState[Level] = 0;
		if (SUCCEEDED(hr) && (st & 1))
		{
			IDirect3DSurface9 *Src = nullptr, *Dst = nullptr;
			HRESULT up = D3DERR_INVALIDCALL;
			if (SUCCEEDED(Twin->GetSurfaceLevel(Level, &Src)) && SUCCEEDED(ProxyInterface->GetSurfaceLevel(Level, &Dst)))
				up = RcvrUploadSurface(Device->GetProxyInterface(), Src, Dst, (st & 2) ? &RcvrLockRect[Level] : nullptr);
			InterlockedIncrement(SUCCEEDED(up) ? &g_rcvrEx.uploads : &g_rcvrEx.failedUploads);
			if (Src) Src->Release();
			if (Dst) Dst->Release();
		}
		return hr;
	}
	return ProxyInterface->UnlockRect(Level);
}
HRESULT STDMETHODCALLTYPE Direct3DTexture8::AddDirtyRect(const RECT *pDirtyRect)
{
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		return D3D_OK;     // RCVR: a stand-in is uploaded as it is unlocked (a GPU texture has no dirty regions)
	return ProxyInterface->AddDirtyRect(pDirtyRect);
}

Direct3DCubeTexture8::Direct3DCubeTexture8(Direct3DDevice8 *device, IDirect3DCubeTexture9 *ProxyInterface) :
	Device(device),
	ProxyInterface(ProxyInterface)
{
	Device->ProxyAddressLookupTable->SaveAddress(this, ProxyInterface);
}
Direct3DCubeTexture8::~Direct3DCubeTexture8()
{
}

HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::QueryInterface(REFIID riid, void **ppvObj)
{
	if (ppvObj == nullptr)
		return E_POINTER;

	if (riid == __uuidof(IDirect3DCubeTexture8) ||
		riid == __uuidof(IUnknown) ||
		riid == __uuidof(IDirect3DResource8) ||
		riid == __uuidof(IDirect3DBaseTexture8))
	{
		AddRef();
		*ppvObj = static_cast<IDirect3DCubeTexture8 *>(this);

		return S_OK;
	}

	const HRESULT hr = ProxyInterface->QueryInterface(ConvertREFIID(riid), ppvObj);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppvObj, Device);

	return hr;
}
ULONG STDMETHODCALLTYPE Direct3DCubeTexture8::AddRef()
{
	return ProxyInterface->AddRef();
}
ULONG STDMETHODCALLTYPE Direct3DCubeTexture8::Release()
{
	return ProxyInterface->Release();
}

HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::GetDevice(IDirect3DDevice8 **ppDevice)
{
	if (ppDevice == nullptr)
		return D3DERR_INVALIDCALL;

	Device->AddRef();
	*ppDevice = Device;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData, DWORD Flags)
{
	return ProxyInterface->SetPrivateData(refguid, pData, SizeOfData, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData)
{
	return ProxyInterface->GetPrivateData(refguid, pData, pSizeOfData);
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::FreePrivateData(REFGUID refguid)
{
	return ProxyInterface->FreePrivateData(refguid);
}
DWORD STDMETHODCALLTYPE Direct3DCubeTexture8::SetPriority(DWORD PriorityNew)
{
	return ProxyInterface->SetPriority(PriorityNew);
}
DWORD STDMETHODCALLTYPE Direct3DCubeTexture8::GetPriority()
{
	return ProxyInterface->GetPriority();
}
void STDMETHODCALLTYPE Direct3DCubeTexture8::PreLoad()
{
	ProxyInterface->PreLoad();
}
D3DRESOURCETYPE STDMETHODCALLTYPE Direct3DCubeTexture8::GetType()
{
	return D3DRTYPE_CUBETEXTURE;
}

DWORD STDMETHODCALLTYPE Direct3DCubeTexture8::SetLOD(DWORD LODNew)
{
	return ProxyInterface->SetLOD(LODNew);
}
DWORD STDMETHODCALLTYPE Direct3DCubeTexture8::GetLOD()
{
	return ProxyInterface->GetLOD();
}
DWORD STDMETHODCALLTYPE Direct3DCubeTexture8::GetLevelCount()
{
	return ProxyInterface->GetLevelCount();
}

HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::GetLevelDesc(UINT Level, D3DSURFACE_DESC8 *pDesc)
{
	if (pDesc == nullptr)
		return D3DERR_INVALIDCALL;

	D3DSURFACE_DESC SurfaceDesc;

	const HRESULT hr = ProxyInterface->GetLevelDesc(Level, &SurfaceDesc);
	if (FAILED(hr))
		return hr;

	ConvertSurfaceDesc(SurfaceDesc, *pDesc);
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		pDesc->Pool = D3DPOOL_MANAGED;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::GetCubeMapSurface(D3DCUBEMAP_FACES FaceType, UINT Level, IDirect3DSurface8 **ppCubeMapSurface)
{
	if (ppCubeMapSurface == nullptr)
		return D3DERR_INVALIDCALL;

	*ppCubeMapSurface = nullptr;

	IDirect3DSurface9 *SurfaceInterface = nullptr;

	const HRESULT hr = ProxyInterface->GetCubeMapSurface(FaceType, Level, &SurfaceInterface);
	if (FAILED(hr))
		return hr;

	*ppCubeMapSurface = Device->ProxyAddressLookupTable->FindAddress<Direct3DSurface8>(SurfaceInterface);

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::LockRect(D3DCUBEMAP_FACES FaceType, UINT Level, D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags)
{
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		const HRESULT hr = static_cast<IDirect3DCubeTexture9 *>(h->twin)->LockRect(FaceType, Level, pLockedRect, pRect, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_NO_DIRTY_UPDATE));
		const UINT f = static_cast<UINT>(FaceType);
		if (SUCCEEDED(hr) && f < 6 && Level < 16)
		{
			RcvrLockState[f][Level] = (BYTE)(((Flags & D3DLOCK_READONLY) ? 0 : 1) | (pRect ? 2 : 0));
			if (pRect) RcvrLockRect[f][Level] = *pRect;
		}
		return hr;
	}
	return ProxyInterface->LockRect(FaceType, Level, pLockedRect, pRect, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::UnlockRect(D3DCUBEMAP_FACES FaceType, UINT Level)
{
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		IDirect3DCubeTexture9 *Twin = static_cast<IDirect3DCubeTexture9 *>(h->twin);
		const HRESULT hr = Twin->UnlockRect(FaceType, Level);
		const UINT f = static_cast<UINT>(FaceType);
		const bool known = f < 6 && Level < 16;
		const BYTE st = known ? RcvrLockState[f][Level] : 1;
		if (known) RcvrLockState[f][Level] = 0;
		if (SUCCEEDED(hr) && (st & 1))
		{
			IDirect3DSurface9 *Src = nullptr, *Dst = nullptr;
			HRESULT up = D3DERR_INVALIDCALL;
			if (SUCCEEDED(Twin->GetCubeMapSurface(FaceType, Level, &Src)) && SUCCEEDED(ProxyInterface->GetCubeMapSurface(FaceType, Level, &Dst)))
				up = RcvrUploadSurface(Device->GetProxyInterface(), Src, Dst, (st & 2) ? &RcvrLockRect[f][Level] : nullptr);
			InterlockedIncrement(SUCCEEDED(up) ? &g_rcvrEx.uploads : &g_rcvrEx.failedUploads);
			if (Src) Src->Release();
			if (Dst) Dst->Release();
		}
		return hr;
	}
	return ProxyInterface->UnlockRect(FaceType, Level);
}
HRESULT STDMETHODCALLTYPE Direct3DCubeTexture8::AddDirtyRect(D3DCUBEMAP_FACES FaceType, const RECT *pDirtyRect)
{
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		return D3D_OK;
	return ProxyInterface->AddDirtyRect(FaceType, pDirtyRect);
}

Direct3DVolumeTexture8::Direct3DVolumeTexture8(Direct3DDevice8 *device, IDirect3DVolumeTexture9 *ProxyInterface) :
	Device(device),
	ProxyInterface(ProxyInterface)
{
	Device->ProxyAddressLookupTable->SaveAddress(this, ProxyInterface);
}
Direct3DVolumeTexture8::~Direct3DVolumeTexture8()
{
}

HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::QueryInterface(REFIID riid, void **ppvObj)
{
	if (ppvObj == nullptr)
		return E_POINTER;

	if (riid == __uuidof(IDirect3DVolumeTexture8) ||
		riid == __uuidof(IUnknown) ||
		riid == __uuidof(IDirect3DResource8) ||
		riid == __uuidof(IDirect3DBaseTexture8))
	{
		AddRef();
		*ppvObj = static_cast<IDirect3DVolumeTexture8 *>(this);

		return S_OK;
	}

	const HRESULT hr = ProxyInterface->QueryInterface(ConvertREFIID(riid), ppvObj);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppvObj, Device);

	return hr;
}
ULONG STDMETHODCALLTYPE Direct3DVolumeTexture8::AddRef()
{
	return ProxyInterface->AddRef();
}
ULONG STDMETHODCALLTYPE Direct3DVolumeTexture8::Release()
{
	return ProxyInterface->Release();
}

HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::GetDevice(IDirect3DDevice8 **ppDevice)
{
	if (ppDevice == nullptr)
		return D3DERR_INVALIDCALL;

	Device->AddRef();
	*ppDevice = Device;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData, DWORD Flags)
{
	return ProxyInterface->SetPrivateData(refguid, pData, SizeOfData, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData)
{
	return ProxyInterface->GetPrivateData(refguid, pData, pSizeOfData);
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::FreePrivateData(REFGUID refguid)
{
	return ProxyInterface->FreePrivateData(refguid);
}
DWORD STDMETHODCALLTYPE Direct3DVolumeTexture8::SetPriority(DWORD PriorityNew)
{
	return ProxyInterface->SetPriority(PriorityNew);
}
DWORD STDMETHODCALLTYPE Direct3DVolumeTexture8::GetPriority()
{
	return ProxyInterface->GetPriority();
}
void STDMETHODCALLTYPE Direct3DVolumeTexture8::PreLoad()
{
	ProxyInterface->PreLoad();
}
D3DRESOURCETYPE STDMETHODCALLTYPE Direct3DVolumeTexture8::GetType()
{
	return D3DRTYPE_VOLUMETEXTURE;
}

DWORD STDMETHODCALLTYPE Direct3DVolumeTexture8::SetLOD(DWORD LODNew)
{
	return ProxyInterface->SetLOD(LODNew);
}
DWORD STDMETHODCALLTYPE Direct3DVolumeTexture8::GetLOD()
{
	return ProxyInterface->GetLOD();
}
DWORD STDMETHODCALLTYPE Direct3DVolumeTexture8::GetLevelCount()
{
	return ProxyInterface->GetLevelCount();
}

HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::GetLevelDesc(UINT Level, D3DVOLUME_DESC8 *pDesc)
{
	if (pDesc == nullptr)
		return D3DERR_INVALIDCALL;

	D3DVOLUME_DESC VolumeDesc;

	const HRESULT hr = ProxyInterface->GetLevelDesc(Level, &VolumeDesc);
	if (FAILED(hr))
		return hr;

	ConvertVolumeDesc(VolumeDesc, *pDesc);
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		pDesc->Pool = D3DPOOL_MANAGED;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::GetVolumeLevel(UINT Level, IDirect3DVolume8 **ppVolumeLevel)
{
	if (ppVolumeLevel == nullptr)
		return D3DERR_INVALIDCALL;

	*ppVolumeLevel = nullptr;

	IDirect3DVolume9 *VolumeInterface = nullptr;

	const HRESULT hr = ProxyInterface->GetVolumeLevel(Level, &VolumeInterface);
	if (FAILED(hr))
		return hr;

	*ppVolumeLevel = Device->ProxyAddressLookupTable->FindAddress<Direct3DVolume8>(VolumeInterface);

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::LockBox(UINT Level, D3DLOCKED_BOX *pLockedVolume, const D3DBOX *pBox, DWORD Flags)
{
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		const HRESULT hr = static_cast<IDirect3DVolumeTexture9 *>(h->twin)->LockBox(Level, pLockedVolume, pBox, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_NO_DIRTY_UPDATE));
		if (SUCCEEDED(hr) && Level < 16)
			RcvrLockState[Level] = (Flags & D3DLOCK_READONLY) ? 0 : 1;
		return hr;
	}
	return ProxyInterface->LockBox(Level, pLockedVolume, pBox, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::UnlockBox(UINT Level)
{
	RcvrHold *h = RcvrEmu ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		IDirect3DVolumeTexture9 *Twin = static_cast<IDirect3DVolumeTexture9 *>(h->twin);
		const HRESULT hr = Twin->UnlockBox(Level);
		const BYTE st = Level < 16 ? RcvrLockState[Level] : 1;
		if (Level < 16) RcvrLockState[Level] = 0;
		if (SUCCEEDED(hr) && (st & 1))
		{
			// (volumes have no per-level copy: the whole twin goes up)
			Twin->AddDirtyBox(nullptr);
			const HRESULT up = Device->GetProxyInterface()->UpdateTexture(Twin, ProxyInterface);
			InterlockedIncrement(SUCCEEDED(up) ? &g_rcvrEx.uploads : &g_rcvrEx.failedUploads);
		}
		return hr;
	}
	return ProxyInterface->UnlockBox(Level);
}
HRESULT STDMETHODCALLTYPE Direct3DVolumeTexture8::AddDirtyBox(const D3DBOX *pDirtyBox)
{
	if (RcvrEmu && RcvrHoldOf(ProxyInterface) != nullptr)
		return D3D_OK;
	return ProxyInterface->AddDirtyBox(pDirtyBox);
}
