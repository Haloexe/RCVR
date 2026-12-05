/**
 * Copyright (C) 2015 Patrick Mours. All rights reserved.
 * License: https://github.com/crosire/d3d8to9#license
 */

#include "d3d8to9.hpp"

Direct3DSurface8::Direct3DSurface8(Direct3DDevice8 *Device, IDirect3DSurface9 *ProxyInterface) :
	Device(Device), ProxyInterface(ProxyInterface)
{
	Device->ProxyAddressLookupTable->SaveAddress(this, ProxyInterface);
}
Direct3DSurface8::~Direct3DSurface8()
{
}

HRESULT STDMETHODCALLTYPE Direct3DSurface8::QueryInterface(REFIID riid, void **ppvObj)
{
	if (ppvObj == nullptr)
		return E_POINTER;

	if (riid == __uuidof(IDirect3DSurface8) ||
		riid == __uuidof(IUnknown))
	{
		AddRef();
		*ppvObj = static_cast<IDirect3DSurface8 *>(this);

		return S_OK;
	}

	const HRESULT hr = ProxyInterface->QueryInterface(ConvertREFIID(riid), ppvObj);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppvObj, Device);

	return hr;
}
ULONG STDMETHODCALLTYPE Direct3DSurface8::AddRef()
{
	return ProxyInterface->AddRef();
}
ULONG STDMETHODCALLTYPE Direct3DSurface8::Release()
{
	return ProxyInterface->Release();
}

HRESULT STDMETHODCALLTYPE Direct3DSurface8::GetDevice(IDirect3DDevice8 **ppDevice)
{
	if (ppDevice == nullptr)
		return D3DERR_INVALIDCALL;

	Device->AddRef();

	*ppDevice = Device;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData, DWORD Flags)
{
	return ProxyInterface->SetPrivateData(refguid, pData, SizeOfData, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData)
{
	return ProxyInterface->GetPrivateData(refguid, pData, pSizeOfData);
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::FreePrivateData(REFGUID refguid)
{
	return ProxyInterface->FreePrivateData(refguid);
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::GetContainer(REFIID riid, void **ppContainer)
{
	const HRESULT hr = ProxyInterface->GetContainer(ConvertREFIID(riid), ppContainer);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppContainer, Device);

	return hr;
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::GetDesc(D3DSURFACE_DESC8 *pDesc)
{
	if (pDesc == nullptr)
		return D3DERR_INVALIDCALL;

	D3DSURFACE_DESC SurfaceDesc;

	const HRESULT hr = ProxyInterface->GetDesc(&SurfaceDesc);
	if (FAILED(hr))
		return hr;

	ConvertSurfaceDesc(SurfaceDesc, *pDesc);
	if (Device->RcvrEx && RcvrHoldOf(ProxyInterface) != nullptr)
		pDesc->Pool = D3DPOOL_MANAGED;     // RCVR: a level of a stand-in for a managed texture

	// RCVR: the Headset resolution picture and its depth buffer (rcvr_ex.h) are the game's back buffer and depth buffer,
	// at their size; the game's own render targets made bigger with it, at the size it asked for
	UINT GameWidth = 0, GameHeight = 0;
	if (ProxyInterface != nullptr && RcvrScaledSurface(ProxyInterface, &GameWidth, &GameHeight))
	{
		const UINT64 Full = (UINT64)pDesc->Width * pDesc->Height;
		if (Full != 0)
			pDesc->Size = (UINT)((UINT64)pDesc->Size * GameWidth * GameHeight / Full);
		pDesc->Width = GameWidth;
		pDesc->Height = GameHeight;
	}

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::LockRect(D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags)
{
	// RCVR: a level of a stand-in for a managed texture (9Ex device) - lock its system-memory twin
	RcvrHold *h = Device->RcvrEx ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		const HRESULT hr = static_cast<IDirect3DSurface9 *>(h->twin)->LockRect(pLockedRect, pRect, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_NO_DIRTY_UPDATE));
		if (SUCCEEDED(hr))
		{
			RcvrLockState = (BYTE)(((Flags & D3DLOCK_READONLY) ? 0 : 1) | (pRect ? 2 : 0));
			if (pRect) RcvrLockRect = *pRect;
		}
		return hr;
	}
	// RCVR: the game reading its back buffer (screenshots) while the Headset resolution picture stands in for it
	// (rcvr_ex.h): a copy of the picture at the back buffer's size. If that can't be made, the picture itself (its top
	// left corner, at the back buffer's size).
	if (ProxyInterface == g_rcvrVbb.bb && g_rcvrVbb.bb != nullptr)
	{
		IDirect3DSurface9 *Copy = RcvrVbbReadback(Device->GetProxyInterface());
		if (Copy != nullptr && SUCCEEDED(Copy->LockRect(pLockedRect, pRect, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK))))
		{
			RcvrVbbLocked = Copy;
			return D3D_OK;
		}
	}
	return ProxyInterface->LockRect(pLockedRect, pRect, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DSurface8::UnlockRect()
{
	if (RcvrVbbLocked != nullptr)
	{
		IDirect3DSurface9 *Copy = RcvrVbbLocked;
		RcvrVbbLocked = nullptr;
		return Copy->UnlockRect();
	}
	RcvrHold *h = Device->RcvrEx ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		IDirect3DSurface9 *Twin = static_cast<IDirect3DSurface9 *>(h->twin);
		const HRESULT hr = Twin->UnlockRect();
		const BYTE st = RcvrLockState;
		RcvrLockState = 0;
		if (SUCCEEDED(hr) && (st & 1))
		{
			const HRESULT up = RcvrUploadSurface(Device->GetProxyInterface(), Twin, ProxyInterface, (st & 2) ? &RcvrLockRect : nullptr);
			InterlockedIncrement(SUCCEEDED(up) ? &g_rcvrEx.uploads : &g_rcvrEx.failedUploads);
		}
		return hr;
	}
	return ProxyInterface->UnlockRect();
}
