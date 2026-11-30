/**
 * Copyright (C) 2015 Patrick Mours. All rights reserved.
 * License: https://github.com/crosire/d3d8to9#license
 */

#include "d3d8to9.hpp"

Direct3DVolume8::Direct3DVolume8(Direct3DDevice8 *Device, IDirect3DVolume9 *ProxyInterface) :
	Device(Device), ProxyInterface(ProxyInterface)
{
	Device->ProxyAddressLookupTable->SaveAddress(this, ProxyInterface);
}
Direct3DVolume8::~Direct3DVolume8()
{
}

HRESULT STDMETHODCALLTYPE Direct3DVolume8::QueryInterface(REFIID riid, void **ppvObj)
{
	if (ppvObj == nullptr)
		return E_POINTER;

	if (riid == __uuidof(IDirect3DVolume8) ||
		riid == __uuidof(IUnknown))
	{
		AddRef();
		*ppvObj = static_cast<IDirect3DVolume8 *>(this);

		return S_OK;
	}

	const HRESULT hr = ProxyInterface->QueryInterface(ConvertREFIID(riid), ppvObj);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppvObj, Device);

	return hr;
}
ULONG STDMETHODCALLTYPE Direct3DVolume8::AddRef()
{
	return ProxyInterface->AddRef();
}
ULONG STDMETHODCALLTYPE Direct3DVolume8::Release()
{
	return ProxyInterface->Release();
}

HRESULT STDMETHODCALLTYPE Direct3DVolume8::GetDevice(IDirect3DDevice8 **ppDevice)
{
	if (ppDevice == nullptr)
		return D3DERR_INVALIDCALL;

	Device->AddRef();
	*ppDevice = Device;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData, DWORD Flags)
{
	return ProxyInterface->SetPrivateData(refguid, pData, SizeOfData, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData)
{
	return ProxyInterface->GetPrivateData(refguid, pData, pSizeOfData);
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::FreePrivateData(REFGUID refguid)
{
	return ProxyInterface->FreePrivateData(refguid);
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::GetContainer(REFIID riid, void **ppContainer)
{
	const HRESULT hr = ProxyInterface->GetContainer(ConvertREFIID(riid), ppContainer);
	if (SUCCEEDED(hr))
		GenericQueryInterface(riid, ppContainer, Device);

	return hr;
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::GetDesc(D3DVOLUME_DESC8 *pDesc)
{
	if (pDesc == nullptr)
		return D3DERR_INVALIDCALL;

	D3DVOLUME_DESC VolumeDesc;

	const HRESULT hr = ProxyInterface->GetDesc(&VolumeDesc);
	if (FAILED(hr))
		return hr;

	ConvertVolumeDesc(VolumeDesc, *pDesc);
	if (Device->RcvrEx && RcvrHoldOf(ProxyInterface) != nullptr)
		pDesc->Pool = D3DPOOL_MANAGED;

	return D3D_OK;
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::LockBox(D3DLOCKED_BOX *pLockedVolume, const D3DBOX *pBox, DWORD Flags)
{
	// RCVR: a level of a stand-in for a managed volume texture - lock its system-memory twin
	RcvrHold *h = Device->RcvrEx ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		const HRESULT hr = static_cast<IDirect3DVolume9 *>(h->twin)->LockBox(pLockedVolume, pBox, Flags & (D3DLOCK_READONLY | D3DLOCK_NOSYSLOCK | D3DLOCK_NO_DIRTY_UPDATE));
		if (SUCCEEDED(hr))
			RcvrLockState = (Flags & D3DLOCK_READONLY) ? 0 : 1;
		return hr;
	}
	return ProxyInterface->LockBox(pLockedVolume, pBox, Flags);
}
HRESULT STDMETHODCALLTYPE Direct3DVolume8::UnlockBox()
{
	RcvrHold *h = Device->RcvrEx ? RcvrHoldOf(ProxyInterface) : nullptr;
	if (h != nullptr && h->twin != nullptr)
	{
		IDirect3DVolume9 *Twin = static_cast<IDirect3DVolume9 *>(h->twin);
		const HRESULT hr = Twin->UnlockBox();
		const BYTE st = RcvrLockState;
		RcvrLockState = 0;
		if (SUCCEEDED(hr) && st)
		{
			// the whole twin texture goes up (volumes have no per-level copy)
			IDirect3DVolumeTexture9 *Src = nullptr, *Dst = nullptr;
			HRESULT up = D3DERR_INVALIDCALL;
			if (SUCCEEDED(Twin->GetContainer(__uuidof(IDirect3DVolumeTexture9), reinterpret_cast<void **>(&Src))) &&
				SUCCEEDED(ProxyInterface->GetContainer(__uuidof(IDirect3DVolumeTexture9), reinterpret_cast<void **>(&Dst))))
			{
				Src->AddDirtyBox(nullptr);
				up = Device->GetProxyInterface()->UpdateTexture(Src, Dst);
			}
			InterlockedIncrement(SUCCEEDED(up) ? &g_rcvrEx.uploads : &g_rcvrEx.failedUploads);
			if (Src) Src->Release();
			if (Dst) Dst->Release();
		}
		return hr;
	}
	return ProxyInterface->UnlockBox();
}
