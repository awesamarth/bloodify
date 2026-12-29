// In Windows SDKs before 10.0.20348 two calls have a wrong shape in C: they answer through a pointer, and the header says by
// value. The window toolkit is written for the newer ones. `build.ps1` puts this file before the SDK's.
#include_next <d3d12.h>
#ifndef BLOODIFY_D3D12
#define BLOODIFY_D3D12
#undef ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart
#undef ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart
#define ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(This, out) \
    (((void(STDMETHODCALLTYPE *)(ID3D12DescriptorHeap *, D3D12_CPU_DESCRIPTOR_HANDLE *))(void *)(This)->lpVtbl->GetCPUDescriptorHandleForHeapStart)(This, out))
#define ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(This, out) \
    (((void(STDMETHODCALLTYPE *)(ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE *))(void *)(This)->lpVtbl->GetGPUDescriptorHandleForHeapStart)(This, out))
#endif
