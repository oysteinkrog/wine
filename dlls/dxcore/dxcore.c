/*
 * Copyright (C) 2023 Mohamad Al-Jaf
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#define COBJMACROS
#include "initguid.h"
#include "dxcore.h"
#include "wine/wined3d.h"
#include "winreg.h"
#include "setupapi.h"
#include "devguid.h"
#include "devpkey.h"
#include "winternl.h"
#include "ddk/d3dkmthk.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dxcore);

DEFINE_DEVPROPKEY(DEVPROPKEY_GPU_LUID, 0x60b193cb, 0x5276, 0x4d0f, 0x96, 0xfc, 0xf1, 0x73, 0xab, 0xad, 0x3e, 0xc6, 2);

struct dxcore_adapter
{
    IDXCoreAdapter IDXCoreAdapter_iface;
    LONG refcount;

    struct wined3d_adapter_identifier identifier;
    char driver_description[128];
    UINT64 reservation[2]; /* SetState(AdapterMemoryBudget), per DXCoreSegmentGroup */
};

static inline struct dxcore_adapter *impl_from_IDXCoreAdapter(IDXCoreAdapter *iface)
{
    return CONTAINING_RECORD(iface, struct dxcore_adapter, IDXCoreAdapter_iface);
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_QueryInterface(IDXCoreAdapter *iface, REFIID riid, void **out)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);

    TRACE("iface %p, riid %s, out %p.\n", iface, debugstr_guid(riid), out);

    if (IsEqualGUID(riid, &IID_IDXCoreAdapter)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        *out = &adapter->IDXCoreAdapter_iface;
        IUnknown_AddRef((IUnknown *)*out);
        return S_OK;
    }

    FIXME("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_AddRef(IDXCoreAdapter *iface)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);
    ULONG refcount = InterlockedIncrement(&adapter->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_Release(IDXCoreAdapter *iface)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);
    ULONG refcount = InterlockedDecrement(&adapter->refcount);

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
        free(adapter);

    return refcount;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_IsValid(IDXCoreAdapter *iface)
{
    FIXME("iface %p stub!\n", iface);
    return FALSE;
}

/* Mesa's CPU Vulkan driver (lavapipe): vendor 0x10005, VK_VENDOR_ID_MESA, of which a PCI id keeps 16 bits. */
static BOOL is_software_adapter(const struct dxcore_adapter *adapter)
{
    return (adapter->identifier.vendor_id & 0xffff) == 0x0005;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_IsAttributeSupported(IDXCoreAdapter *iface, REFGUID attribute)
{
    TRACE("iface %p, attribute %s.\n", iface, debugstr_guid(attribute));

    /* All enumerated adapters are hardware graphics adapters. */
    if (IsEqualGUID(attribute, &DXCORE_ADAPTER_ATTRIBUTE_D3D11_GRAPHICS)
            || IsEqualGUID(attribute, &DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS)
            || IsEqualGUID(attribute, &DXCORE_ADAPTER_ATTRIBUTE_D3D12_CORE_COMPUTE))
        return TRUE;

    FIXME("Unhandled attribute %s.\n", debugstr_guid(attribute));
    return FALSE;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_IsPropertySupported(IDXCoreAdapter *iface, DXCoreAdapterProperty property)
{
    TRACE("iface %p, property %u.\n", iface, property);

    switch (property)
    {
        case InstanceLuid:
        case DriverVersion:
        case DriverDescription:
        case HardwareID:
        case DedicatedAdapterMemory:
        case DedicatedSystemMemory:
        case SharedSystemMemory:
        case IsHardware:
        case IsIntegrated:
        case IsDetachable:
            return TRUE;
        default:
            FIXME("Unhandled property %u.\n", property);
            return FALSE;
    }
}

static HRESULT dxcore_adapter_get_property_size(struct dxcore_adapter *adapter,
        DXCoreAdapterProperty property, size_t *size)
{
    static const size_t property_sizes[] =
    {
        [InstanceLuid] = sizeof(LUID),
        [DriverVersion] = sizeof(LARGE_INTEGER),
        [HardwareID] = sizeof(DXCoreHardwareID),
        [DedicatedAdapterMemory] = sizeof(UINT64),
        [DedicatedSystemMemory] = sizeof(UINT64),
        [SharedSystemMemory] = sizeof(UINT64),
        [IsHardware] = sizeof(BYTE),
        [IsIntegrated] = sizeof(BYTE),
        [IsDetachable] = sizeof(BYTE),
    };

    switch (property)
    {
        case InstanceLuid:
        case DriverVersion:
        case HardwareID:
        case DedicatedAdapterMemory:
        case DedicatedSystemMemory:
        case SharedSystemMemory:
        case IsHardware:
        case IsIntegrated:
        case IsDetachable:
            *size = property_sizes[property];
            return S_OK;
        case DriverDescription:
            *size = strlen(adapter->driver_description) + 1;
            return S_OK;

        default:
            FIXME("Property %u not implemented.\n", property);
            return DXGI_ERROR_INVALID_CALL;
    }
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_GetProperty(IDXCoreAdapter *iface, DXCoreAdapterProperty property,
        size_t buffer_size, void *buffer)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);
    size_t size;
    HRESULT hr;

    TRACE("iface %p, property %u, buffer_size %Iu, buffer %p\n", iface, property, buffer_size, buffer);

    if (!buffer)
        return E_POINTER;

    if (FAILED(hr = dxcore_adapter_get_property_size(adapter, property, &size)))
        return hr;

    if (property == DriverDescription && buffer && buffer_size)
        *(char *)buffer = 0;

    if (buffer_size < size)
        return E_INVALIDARG;

    switch (property)
    {
        case InstanceLuid:
            *(LUID *)buffer = adapter->identifier.adapter_luid;
            break;

        case DriverVersion:
        {
            *(LARGE_INTEGER *)buffer = adapter->identifier.driver_version;
            break;
        }

        case HardwareID:
        {
            struct DXCoreHardwareID *hardware_id = buffer;

            hardware_id->vendorID = adapter->identifier.vendor_id;
            hardware_id->deviceID = adapter->identifier.device_id;
            hardware_id->subSysID = adapter->identifier.subsystem_id;
            hardware_id->revision = adapter->identifier.revision;
            break;
        }

        case DedicatedAdapterMemory:
            *(UINT64 *)buffer = adapter->identifier.video_memory;
            break;

        case DedicatedSystemMemory:
            FIXME("Returning 0 for DedicatedSystemMemory.\n");
            *(UINT64 *)buffer = 0;
            break;

        case SharedSystemMemory:
            *(UINT64 *)buffer = adapter->identifier.shared_system_memory;
            break;

        case IsHardware:
            *(BYTE *)buffer = !is_software_adapter(adapter);
            break;

        case IsIntegrated:
            /* Intel adapters are integrated, everything else is treated as discrete. */
            *(BYTE *)buffer = adapter->identifier.vendor_id == 0x8086;
            break;

        case IsDetachable:
            *(BYTE *)buffer = 0;
            break;

        case DriverDescription:
        {
            memcpy(buffer, adapter->identifier.description, size);
            break;
        }

        default:
            break;
    }

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_GetPropertySize(IDXCoreAdapter *iface, DXCoreAdapterProperty property,
        size_t *buffer_size)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);

    TRACE("iface %p, property %u, buffer_size %p.\n", iface, property, buffer_size);

    if (!buffer_size)
        return E_POINTER;

    return dxcore_adapter_get_property_size(adapter, property, buffer_size);
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_IsQueryStateSupported(IDXCoreAdapter *iface, DXCoreAdapterState property)
{
    TRACE("iface %p, property %u.\n", iface, property);

    if (property == AdapterMemoryBudget)
        return TRUE;
    FIXME("Unhandled state %u.\n", property);
    return FALSE;
}

/* The budget and usage the Vulkan driver reports for this process (VK_EXT_memory_budget, through win32u). The driver
 * counts what other processes hold, so the budget shrinks as the GPU fills. A budget of the whole card let Windows ML
 * (Lightroom Classic's AI masks) reserve memory that other apps already used, and the driver crashed in
 * vkAllocateMemory. */
static BOOL query_video_memory(struct dxcore_adapter *adapter, DXCoreSegmentGroup segment_group,
        DXCoreAdapterMemoryBudget *budget)
{
    D3DKMT_QUERYVIDEOMEMORYINFO query = {0};
    D3DKMT_OPENADAPTERFROMLUID open = {0};
    D3DKMT_CLOSEADAPTER close = {0};
    BOOL ret;

    if (segment_group > NonLocal) return FALSE;
    memcpy(&open.AdapterLuid, &adapter->identifier.adapter_luid, sizeof(open.AdapterLuid));
    if (D3DKMTOpenAdapterFromLuid(&open)) return FALSE;

    query.hAdapter = open.hAdapter;
    query.MemorySegmentGroup = segment_group == Local ? D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL
            : D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL;
    ret = !D3DKMTQueryVideoMemoryInfo(&query) && query.Budget;
    if (ret)
    {
        budget->budget = query.Budget;
        budget->currentUsage = query.CurrentUsage;
        budget->availableForReservation = query.Budget / 2;
        TRACE("segment group %u: budget %I64u MB, usage %I64u MB.\n", segment_group,
                query.Budget >> 20, query.CurrentUsage >> 20);
    }
    close.hAdapter = open.hAdapter;
    D3DKMTCloseAdapter(&close);
    return ret;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_QueryState(IDXCoreAdapter *iface, DXCoreAdapterState state, size_t state_details_size,
        const void *state_details, size_t buffer_size, void *buffer)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);
    const DXCoreAdapterMemoryBudgetNodeSegmentGroup *group = state_details;
    DXCoreAdapterMemoryBudget *budget = buffer;

    TRACE("iface %p, state %u, state_details_size %Iu, state_details %p, buffer_size %Iu, buffer %p.\n",
            iface, state, state_details_size, state_details, buffer_size, buffer);

    if (state != AdapterMemoryBudget)
    {
        FIXME("Unhandled state %u.\n", state);
        return E_NOTIMPL;
    }
    if (!group || state_details_size < sizeof(*group) || !budget || buffer_size < sizeof(*budget))
        return E_INVALIDARG;

    /* Windows ML (DxO PureRAW 6) treats the E_NOTIMPL this returned before as a failed device and runs inference on
     * the CPU. */
    memset(budget, 0, sizeof(*budget));
    if (!query_video_memory(adapter, group->segmentGroup, budget))
    {
        /* No usage tracking: report the whole segment as the budget, nothing used. */
        budget->budget = group->segmentGroup == Local ? adapter->identifier.video_memory
                : adapter->identifier.shared_system_memory;
        budget->availableForReservation = budget->budget / 2;
    }
    if (group->segmentGroup <= NonLocal)
        budget->currentReservation = adapter->reservation[group->segmentGroup];
    return S_OK;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_IsSetStateSupported(IDXCoreAdapter *iface, DXCoreAdapterState property)
{
    TRACE("iface %p, property %u.\n", iface, property);

    if (property == AdapterMemoryBudget)
        return TRUE;
    FIXME("Unhandled state %u.\n", property);
    return FALSE;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_SetState(IDXCoreAdapter *iface, DXCoreAdapterState state, size_t state_details_size,
        const void *state_details, size_t buffer_size, const void *buffer)
{
    struct dxcore_adapter *adapter = impl_from_IDXCoreAdapter(iface);
    const DXCoreAdapterMemoryBudgetNodeSegmentGroup *group = state_details;

    TRACE("iface %p, state %u, state_details_size %Iu, state_details %p, buffer_size %Iu, buffer %p.\n",
            iface, state, state_details_size, state_details, buffer_size, buffer);

    if (state != AdapterMemoryBudget)
    {
        FIXME("Unhandled state %u.\n", state);
        return E_NOTIMPL;
    }
    if (!group || state_details_size < sizeof(*group) || !buffer || buffer_size < sizeof(UINT64)
            || group->segmentGroup > NonLocal)
        return E_INVALIDARG;

    /* A memory reservation (the D3D12 SetVideoMemoryReservation value). Nothing enforces it; QueryState reports it. */
    adapter->reservation[group->segmentGroup] = *(const UINT64 *)buffer;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_GetFactory(IDXCoreAdapter *iface, REFIID riid, void **out)
{
    FIXME("iface %p, riid %s, out %p stub!\n", iface, debugstr_guid(riid), out);
    return E_NOTIMPL;
}

static const struct IDXCoreAdapterVtbl dxcore_adapter_vtbl =
{
    /* IUnknown methods */
    dxcore_adapter_QueryInterface,
    dxcore_adapter_AddRef,
    dxcore_adapter_Release,
    /* IDXCoreAdapter methods */
    dxcore_adapter_IsValid,
    dxcore_adapter_IsAttributeSupported,
    dxcore_adapter_IsPropertySupported,
    dxcore_adapter_GetProperty,
    dxcore_adapter_GetPropertySize,
    dxcore_adapter_IsQueryStateSupported,
    dxcore_adapter_QueryState,
    dxcore_adapter_IsSetStateSupported,
    dxcore_adapter_SetState,
    dxcore_adapter_GetFactory,
};

struct dxcore_adapter_list
{
    IDXCoreAdapterList IDXCoreAdapterList_iface;
    LONG refcount;

    struct dxcore_adapter **adapters;
    uint32_t adapter_count;
};

static inline struct dxcore_adapter_list *impl_from_IDXCoreAdapterList(IDXCoreAdapterList *iface)
{
    return CONTAINING_RECORD(iface, struct dxcore_adapter_list, IDXCoreAdapterList_iface);
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_list_QueryInterface(IDXCoreAdapterList *iface, REFIID riid, void **out)
{
    struct dxcore_adapter_list *list = impl_from_IDXCoreAdapterList(iface);

    TRACE("iface %p, riid %s, out %p.\n", iface, debugstr_guid(riid), out);

    if (IsEqualGUID(riid, &IID_IDXCoreAdapterList)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        *out = &list->IDXCoreAdapterList_iface;
        IUnknown_AddRef((IUnknown *)*out);
        return S_OK;
    }

    FIXME("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_list_AddRef(IDXCoreAdapterList *iface)
{
    struct dxcore_adapter_list *list = impl_from_IDXCoreAdapterList(iface);
    ULONG refcount = InterlockedIncrement(&list->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_list_Release(IDXCoreAdapterList *iface)
{
    struct dxcore_adapter_list *list = impl_from_IDXCoreAdapterList(iface);
    ULONG refcount = InterlockedDecrement(&list->refcount);

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        for (UINT i = 0; i < list->adapter_count; i++)
        {
            if (list->adapters[i])
                IDXCoreAdapter_Release(&list->adapters[i]->IDXCoreAdapter_iface);
        }
        free(list->adapters);
        free(list);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_list_GetAdapter(IDXCoreAdapterList *iface, uint32_t index,
        REFIID riid, void **out)
{
    struct dxcore_adapter_list *list = impl_from_IDXCoreAdapterList(iface);
    IDXCoreAdapter *adapter;

    TRACE("iface %p, index %u, riid %s, out %p\n", iface, index, debugstr_guid(riid), out);

    if (!out)
        return E_POINTER;

    if (index >= list->adapter_count)
    {
        *out = NULL;
        return E_INVALIDARG;
    }

    adapter = &list->adapters[index]->IDXCoreAdapter_iface;
    TRACE("returning IDXCoreAdapter %p for index %u.\n", adapter, index);
    return IDXCoreAdapter_QueryInterface(adapter, riid, out);
}

static uint32_t STDMETHODCALLTYPE dxcore_adapter_list_GetAdapterCount(IDXCoreAdapterList *iface)
{
    struct dxcore_adapter_list *list = impl_from_IDXCoreAdapterList(iface);

    TRACE("iface %p\n", iface);

    return list->adapter_count;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_list_IsStale(IDXCoreAdapterList *iface)
{
    FIXME("iface %p stub!\n", iface);
    return FALSE;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_list_GetFactory(IDXCoreAdapterList *iface, REFIID riid, void **out)
{
    FIXME("iface %p, riid %s, out %p stub!\n", iface, debugstr_guid(riid), out);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_list_Sort(IDXCoreAdapterList *iface, uint32_t num_preferences,
        const DXCoreAdapterPreference *preferences)
{
    FIXME("iface %p, num_preferences %u, preferences %p stub!\n", iface, num_preferences, preferences);
    return E_NOTIMPL;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_list_IsAdapterPreferenceSupported(IDXCoreAdapterList *iface,
        DXCoreAdapterPreference preference)
{
    FIXME("iface %p, preference %u stub!\n", iface, preference);
    return FALSE;
}

static const struct IDXCoreAdapterListVtbl dxcore_adapter_list_vtbl =
{
    /* IUnknown methods */
    dxcore_adapter_list_QueryInterface,
    dxcore_adapter_list_AddRef,
    dxcore_adapter_list_Release,
    /* IDXCoreAdapterList methods */
    dxcore_adapter_list_GetAdapter,
    dxcore_adapter_list_GetAdapterCount,
    dxcore_adapter_list_IsStale,
    dxcore_adapter_list_GetFactory,
    dxcore_adapter_list_Sort,
    dxcore_adapter_list_IsAdapterPreferenceSupported,
};

struct dxcore_adapter_factory
{
    IDXCoreAdapterFactory IDXCoreAdapterFactory_iface;
    LONG refcount;
};

static inline struct dxcore_adapter_factory *impl_from_IDXCoreAdapterFactory(IDXCoreAdapterFactory *iface)
{
    return CONTAINING_RECORD(iface, struct dxcore_adapter_factory, IDXCoreAdapterFactory_iface);
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_factory_QueryInterface(IDXCoreAdapterFactory *iface, REFIID riid, void **out)
{
    struct dxcore_adapter_factory *factory = impl_from_IDXCoreAdapterFactory(iface);

    TRACE("iface %p, riid %s, out %p.\n", iface, debugstr_guid(riid), out);

    if (IsEqualGUID(riid, &IID_IDXCoreAdapterFactory)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        *out = &factory->IDXCoreAdapterFactory_iface;
        IUnknown_AddRef((IUnknown *)*out);
        return S_OK;
    }

    FIXME("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_factory_AddRef(IDXCoreAdapterFactory *iface)
{
    struct dxcore_adapter_factory *factory = impl_from_IDXCoreAdapterFactory(iface);
    ULONG refcount = InterlockedIncrement(&factory->refcount);

    TRACE("%p increasing refcount to %lu.\n", iface, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE dxcore_adapter_factory_Release(IDXCoreAdapterFactory *iface)
{
    struct dxcore_adapter_factory *factory = impl_from_IDXCoreAdapterFactory(iface);
    ULONG refcount = InterlockedDecrement(&factory->refcount);

    TRACE("%p decreasing refcount to %lu.\n", iface, refcount);

    return refcount;
}

static HRESULT dxcore_adapter_create(const struct wined3d_adapter *wined3d_adapter,
        struct dxcore_adapter **ret_adapter)
{
    struct dxcore_adapter *adapter;
    HRESULT hr;

    if (!(adapter = calloc(1, sizeof(*adapter))))
        return E_OUTOFMEMORY;

    adapter->IDXCoreAdapter_iface.lpVtbl = &dxcore_adapter_vtbl;
    adapter->refcount = 1;

    adapter->identifier.description_size = sizeof(adapter->driver_description);
    adapter->identifier.description = adapter->driver_description;
    if (FAILED(hr = wined3d_adapter_get_identifier(wined3d_adapter, 0, &adapter->identifier)))
    {
        free(adapter);
        return hr;
    }

    TRACE("Created adapter %p.\n", adapter);
    *ret_adapter = adapter;
    return S_OK;
}

/* The GPUs as win32u registers them (the display class devices: PCI ids, LUID, DriverDesc, DriverVersion, memory),
 * the data WMI and SetupAPI report. wined3d's identifier is only a fallback: its card tables stop at old GPUs and,
 * without a GL context (Mesa's EGL on another vendor's X server), it reports a default "Intel(R) HD Graphics 4000"
 * with a 2013 driver, which Premiere Pro rejects as "Hardware out of date". */
static void parse_pci_ids(const WCHAR *id, struct wined3d_adapter_identifier *ident)
{
    const WCHAR *p;
    if ((p = wcsstr(id, L"VEN_"))) ident->vendor_id = wcstoul(p + 4, NULL, 16);
    if ((p = wcsstr(id, L"DEV_"))) ident->device_id = wcstoul(p + 4, NULL, 16);
    if ((p = wcsstr(id, L"SUBSYS_"))) ident->subsystem_id = wcstoul(p + 7, NULL, 16);
    if ((p = wcsstr(id, L"REV_"))) ident->revision = wcstoul(p + 4, NULL, 16);
}

static BOOL registry_adapter(HDEVINFO set, SP_DEVINFO_DATA *dev, struct dxcore_adapter *adapter)
{
    struct wined3d_adapter_identifier *ident = &adapter->identifier;
    WCHAR id[256], driver[128], desc[128], version[64], path[256];
    unsigned int a = 0, b = 0, c = 0, d = 0;
    MEMORYSTATUSEX mem = {.dwLength = sizeof(mem)};
    DEVPROPTYPE type;
    UINT64 luid, size;
    DWORD len;
    HKEY key;

    if (!SetupDiGetDevicePropertyW(set, dev, &DEVPROPKEY_GPU_LUID, &type, (BYTE *)&luid, sizeof(luid), NULL, 0))
        return FALSE;
    if (!SetupDiGetDeviceInstanceIdW(set, dev, id, ARRAY_SIZE(id), NULL)) return FALSE;
    if (!SetupDiGetDevicePropertyW(set, dev, &DEVPKEY_Device_Driver, &type, (BYTE *)driver, sizeof(driver), NULL, 0))
        return FALSE;

    memset(ident, 0, sizeof(*ident));
    ident->description = adapter->driver_description;
    ident->description_size = sizeof(adapter->driver_description);
    memcpy(&ident->adapter_luid, &luid, sizeof(luid));
    parse_pci_ids(id, ident);

    swprintf(path, ARRAY_SIZE(path), L"System\\CurrentControlSet\\Control\\Class\\%s", driver);
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_QUERY_VALUE, &key)) return FALSE;
    len = sizeof(desc);
    if (RegQueryValueExW(key, L"DriverDesc", NULL, NULL, (BYTE *)desc, &len)) desc[0] = 0;
    len = sizeof(version);
    if (!RegQueryValueExW(key, L"DriverVersion", NULL, NULL, (BYTE *)version, &len)
            && swscanf(version, L"%u.%u.%u.%u", &a, &b, &c, &d) == 4)
        ident->driver_version.QuadPart = (UINT64)a << 48 | (UINT64)b << 32 | (UINT64)c << 16 | d;
    len = sizeof(size);
    if (!RegQueryValueExW(key, L"HardwareInformation.qwMemorySize", NULL, NULL, (BYTE *)&size, &len))
        ident->video_memory = size;
    RegCloseKey(key);

    WideCharToMultiByte(CP_ACP, 0, desc, -1, adapter->driver_description, sizeof(adapter->driver_description), NULL, NULL);
    GlobalMemoryStatusEx(&mem);
    ident->shared_system_memory = mem.ullTotalPhys / 2;
    TRACE("%s: %04lx:%04lx %s, driver %s, luid %#I64x, memory %I64u MB.\n", debugstr_w(id), ident->vendor_id,
            ident->device_id, debugstr_a(adapter->driver_description), debugstr_w(version), luid, ident->video_memory >> 20);
    return TRUE;
}

static HRESULT get_registry_adapters(struct dxcore_adapter_list *list)
{
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    struct dxcore_adapter *adapter;
    HDEVINFO set;
    DWORD i, count;

    set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, NULL, NULL, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return E_FAIL;
    for (i = 0; SetupDiEnumDeviceInfo(set, i, &dev); i++)
    {
        if (!(adapter = calloc(1, sizeof(*adapter)))) break;
        adapter->IDXCoreAdapter_iface.lpVtbl = &dxcore_adapter_vtbl;
        adapter->refcount = 1;
        if (!registry_adapter(set, &dev, adapter) || !adapter->identifier.vendor_id)
        {
            free(adapter);
            continue;
        }
        if (!(list->adapters = realloc(list->adapters, (list->adapter_count + 1) * sizeof(*list->adapters))))
        {
            free(adapter);
            list->adapter_count = 0;
            break;
        }
        list->adapters[list->adapter_count++] = adapter;
    }
    SetupDiDestroyDeviceInfoList(set);

    /* Leave the software renderer out when there is a real GPU, as DXVK does: Windows ML picked it, Direct3D 12 then
     * found no such adapter, and inference fell back to the CPU. */
    for (i = count = 0; i < list->adapter_count; i++)
        if (!is_software_adapter(list->adapters[i])) count++;
    if (count && count < list->adapter_count)
    {
        for (i = count = 0; i < list->adapter_count; i++)
        {
            if (is_software_adapter(list->adapters[i])) free(list->adapters[i]);
            else list->adapters[count++] = list->adapters[i];
        }
        list->adapter_count = count;
    }
    return list->adapter_count ? S_OK : E_FAIL;
}

static HRESULT get_adapters(struct dxcore_adapter_list *list)
{
    struct wined3d *wined3d;
    HRESULT hr = S_OK;

    if (SUCCEEDED(get_registry_adapters(list)))
        return S_OK;
    if (!(wined3d = wined3d_create(0)))
        return E_FAIL;

    if (!(list->adapter_count = wined3d_get_adapter_count(wined3d)))
        goto done;

    if (!(list->adapters = calloc(list->adapter_count, sizeof(*list->adapters))))
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }

    for (UINT i = 0; i < list->adapter_count; i++)
    {
        if (FAILED(hr = dxcore_adapter_create(wined3d_get_adapter(wined3d, i), &list->adapters[i])))
            goto done;
    }

done:
    wined3d_decref(wined3d);
    return hr;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_factory_CreateAdapterList(IDXCoreAdapterFactory *iface, uint32_t num_attributes,
        const GUID *filter_attributes, REFIID riid, void **out)
{
    struct dxcore_adapter_list *list;
    HRESULT hr;

    FIXME("iface %p, num_attributes %u, filter_attributes %p, riid %s, out %p semi-stub!\n", iface, num_attributes, filter_attributes,
            debugstr_guid(riid), out);

    if (!out)
        return E_POINTER;

    *out = NULL;

    if (!num_attributes || !filter_attributes)
        return E_INVALIDARG;

    if (!(list = calloc(1, sizeof(*list))))
        return E_OUTOFMEMORY;

    list->IDXCoreAdapterList_iface.lpVtbl = &dxcore_adapter_list_vtbl;
    list->refcount = 1;
    if (FAILED(hr = get_adapters(list)))
    {
        IDXCoreAdapterList_Release(&list->IDXCoreAdapterList_iface);
        return hr;
    }

    hr = IDXCoreAdapterList_QueryInterface(&list->IDXCoreAdapterList_iface, riid, out);
    IDXCoreAdapterList_Release(&list->IDXCoreAdapterList_iface);
    TRACE("created IDXCoreAdapterList %p.\n", *out);
    return hr;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_factory_GetAdapterByLuid(IDXCoreAdapterFactory *iface, REFLUID adapter_luid,
        REFIID riid, void **out)
{
    struct dxcore_adapter *adapter;
    struct wined3d *wined3d;
    uint32_t count;
    HRESULT hr;

    TRACE("iface %p, adapter_luid %p, riid %s, out %p.\n", iface, adapter_luid, debugstr_guid(riid), out);

    {
        struct dxcore_adapter_list reg = {0};
        HRESULT found = E_INVALIDARG;

        if (SUCCEEDED(get_registry_adapters(&reg)))
        {
            for (uint32_t i = 0; i < reg.adapter_count; ++i)
            {
                if (found == E_INVALIDARG && !memcmp(adapter_luid, &reg.adapters[i]->identifier.adapter_luid, sizeof(LUID)))
                    found = IDXCoreAdapter_QueryInterface(&reg.adapters[i]->IDXCoreAdapter_iface, riid, out);
                IDXCoreAdapter_Release(&reg.adapters[i]->IDXCoreAdapter_iface);
            }
            free(reg.adapters);
            if (found != E_INVALIDARG) return found;
        }
    }

    if (!(wined3d = wined3d_create(0)))
        return E_FAIL;

    count = wined3d_get_adapter_count(wined3d);
    for (uint32_t i = 0; i < count; ++i)
    {
        struct wined3d_adapter_identifier adapter_id = {0};
        struct wined3d_adapter *wined3d_adapter;

        wined3d_adapter = wined3d_get_adapter(wined3d, i);
        wined3d_adapter_get_identifier(wined3d_adapter, 0, &adapter_id);

        if (!memcmp(adapter_luid, &adapter_id.adapter_luid, sizeof(LUID)))
        {
            hr = dxcore_adapter_create(wined3d_adapter, &adapter);
            wined3d_decref(wined3d);

            if (SUCCEEDED(hr))
            {
                hr = IDXCoreAdapter_QueryInterface(&adapter->IDXCoreAdapter_iface, riid, out);
                IDXCoreAdapter_Release(&adapter->IDXCoreAdapter_iface);
            }
            return hr;
        }
    }

    wined3d_decref(wined3d);
    return E_INVALIDARG;
}

static BOOL STDMETHODCALLTYPE dxcore_adapter_factory_IsNotificationTypeSupported(IDXCoreAdapterFactory *iface, DXCoreNotificationType type)
{
    FIXME("iface %p, type %u stub!\n", iface, type);
    return FALSE;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_factory_RegisterEventNotification(IDXCoreAdapterFactory *iface, IUnknown *dxcore_object,
        DXCoreNotificationType type, PFN_DXCORE_NOTIFICATION_CALLBACK callback, void *callback_context, uint32_t *event_cookie)
{
    FIXME("iface %p, dxcore_object %p, type %u, callback %p, callback_context %p, event_cookie %p stub!\n", iface, dxcore_object, type, callback,
            callback_context, event_cookie);
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE dxcore_adapter_factory_UnregisterEventNotification(IDXCoreAdapterFactory *iface, uint32_t event_cookie)
{
    FIXME("iface %p, event_cookie %u stub!\n", iface, event_cookie);
    return E_NOTIMPL;
}

static const struct IDXCoreAdapterFactoryVtbl dxcore_adapter_factory_vtbl =
{
    /* IUnknown methods */
    dxcore_adapter_factory_QueryInterface,
    dxcore_adapter_factory_AddRef,
    dxcore_adapter_factory_Release,
    /* IDXCoreAdapterFactory methods */
    dxcore_adapter_factory_CreateAdapterList,
    dxcore_adapter_factory_GetAdapterByLuid,
    dxcore_adapter_factory_IsNotificationTypeSupported,
    dxcore_adapter_factory_RegisterEventNotification,
    dxcore_adapter_factory_UnregisterEventNotification,
};

static struct dxcore_adapter_factory dxcore_adapter_factory = {
    .IDXCoreAdapterFactory_iface.lpVtbl = &dxcore_adapter_factory_vtbl,
    .refcount = 0
};

HRESULT STDMETHODCALLTYPE DXCoreCreateAdapterFactory(REFIID riid, void **out)
{
    HRESULT hr;

    TRACE("riid %s, out %p\n", debugstr_guid(riid), out);

    if (!out)
        return E_POINTER;

    hr = IDXCoreAdapterFactory_QueryInterface(&dxcore_adapter_factory.IDXCoreAdapterFactory_iface, riid, out);
    if (SUCCEEDED(hr))
        TRACE("returning factory %p\n", *out);

    return hr;
}
