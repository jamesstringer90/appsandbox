#pragma once
#include <windows.h>
#include <unknwn.h>

typedef struct AsbDCompDevice AsbDCompDevice;
typedef struct AsbDCompTarget AsbDCompTarget;

typedef struct AsbDCompDeviceVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(AsbDCompDevice*,REFIID,void**);
    ULONG (STDMETHODCALLTYPE *AddRef)(AsbDCompDevice*);
    ULONG (STDMETHODCALLTYPE *Release)(AsbDCompDevice*);
    HRESULT (STDMETHODCALLTYPE *Commit)(AsbDCompDevice*);
    HRESULT (STDMETHODCALLTYPE *WaitForCommitCompletion)(AsbDCompDevice*);
    HRESULT (STDMETHODCALLTYPE *GetFrameStatistics)(AsbDCompDevice*,void*);
    HRESULT (STDMETHODCALLTYPE *CreateTargetForHwnd)(AsbDCompDevice*,HWND,BOOL,AsbDCompTarget**);
    HRESULT (STDMETHODCALLTYPE *CreateVisual)(AsbDCompDevice*,IUnknown**);
} AsbDCompDeviceVtbl;
struct AsbDCompDevice { const AsbDCompDeviceVtbl *lpVtbl; };

typedef struct AsbDCompTargetVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(AsbDCompTarget*,REFIID,void**);
    ULONG (STDMETHODCALLTYPE *AddRef)(AsbDCompTarget*);
    ULONG (STDMETHODCALLTYPE *Release)(AsbDCompTarget*);
    HRESULT (STDMETHODCALLTYPE *SetRoot)(AsbDCompTarget*,IUnknown*);
} AsbDCompTargetVtbl;
struct AsbDCompTarget { const AsbDCompTargetVtbl *lpVtbl; };

typedef struct AsbDCompVisual AsbDCompVisual;
typedef struct AsbDCompVisualVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(AsbDCompVisual*,REFIID,void**);
    ULONG (STDMETHODCALLTYPE *AddRef)(AsbDCompVisual*);
    ULONG (STDMETHODCALLTYPE *Release)(AsbDCompVisual*);
    HRESULT (STDMETHODCALLTYPE *SetOffsetX)(AsbDCompVisual*,float);
    HRESULT (STDMETHODCALLTYPE *SetOffsetXAnimation)(AsbDCompVisual*,IUnknown*);
    HRESULT (STDMETHODCALLTYPE *SetOffsetY)(AsbDCompVisual*,float);
    HRESULT (STDMETHODCALLTYPE *SetOffsetYAnimation)(AsbDCompVisual*,IUnknown*);
    HRESULT (STDMETHODCALLTYPE *SetTransformMatrix)(AsbDCompVisual*,const void*);
    HRESULT (STDMETHODCALLTYPE *SetTransform)(AsbDCompVisual*,IUnknown*);
    HRESULT (STDMETHODCALLTYPE *SetTransformParent)(AsbDCompVisual*,AsbDCompVisual*);
    HRESULT (STDMETHODCALLTYPE *SetEffect)(AsbDCompVisual*,IUnknown*);
    HRESULT (STDMETHODCALLTYPE *SetBitmapInterpolationMode)(AsbDCompVisual*,int);
    HRESULT (STDMETHODCALLTYPE *SetBorderMode)(AsbDCompVisual*,int);
    HRESULT (STDMETHODCALLTYPE *SetClipRect)(AsbDCompVisual*,const void*);
    HRESULT (STDMETHODCALLTYPE *SetClip)(AsbDCompVisual*,IUnknown*);
    HRESULT (STDMETHODCALLTYPE *SetContent)(AsbDCompVisual*,IUnknown*);
} AsbDCompVisualVtbl;
struct AsbDCompVisual { const AsbDCompVisualVtbl *lpVtbl; };

static const GUID ASB_IID_DCOMP_DEVICE =
    {0xc37ea93a,0xe7aa,0x450d,{0xb1,0x6f,0x97,0x46,0xcb,0x04,0x07,0xf3}};

HRESULT WINAPI DCompositionCreateDevice(IUnknown *dxgi_device,REFIID iid,void **device);

static inline HRESULT asb_dcomp_create_root(HWND hwnd,AsbDCompDevice **device,AsbDCompTarget **target,IUnknown **visual)
{
    HRESULT hr=DCompositionCreateDevice(NULL,&ASB_IID_DCOMP_DEVICE,(void**)device);
    if (SUCCEEDED(hr)) hr=(*device)->lpVtbl->CreateTargetForHwnd(*device,hwnd,TRUE,target);
    if (SUCCEEDED(hr)) hr=(*device)->lpVtbl->CreateVisual(*device,visual);
    if (SUCCEEDED(hr)) hr=(*target)->lpVtbl->SetRoot(*target,*visual);
    if (SUCCEEDED(hr)) hr=(*device)->lpVtbl->Commit(*device);
    return hr;
}
