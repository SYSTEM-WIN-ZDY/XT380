#pragma once

// UEFI 2.10, Console Support, Graphics Output and EDID protocols.
static EFI_GUID gop_probe_active_edid = {0xbd8c1056, 0x9f36, 0x44ec,
                                        {0x92, 0xa8, 0xa6, 0x33, 0x7f, 0x81, 0x79, 0x86}};
static EFI_GUID gop_probe_discovered_edid = {0x1c0c34f6, 0xd380, 0x41fa,
                                            {0xa0, 0x49, 0x8a, 0xd0, 0x6c, 0x1a, 0x66, 0xaa}};

struct GopProbeEdidProtocol
{
    UINT32 size;
    const UINT8 *edid;
};

static XJ_GOP_PROBE GopProbe;

static XJ_GOP_PROBE_STATE gop_probe_state(void)
{
    XJ_GOP_PROBE_STATE state = {0};
    if (!GOP || !GOP->Mode || !GOP->Mode->Info) return state;
    state.framebuffer = GOP->Mode->FrameBufferBase;
    state.bytes = GOP->Mode->FrameBufferSize;
    state.index = GOP->Mode->Mode;
    state.width = GOP->Mode->Info->HorizontalResolution;
    state.height = GOP->Mode->Info->VerticalResolution;
    state.stride = GOP->Mode->Info->PixelsPerScanLine;
    state.format = GOP->Mode->Info->PixelFormat;
    return state;
}

static void gop_probe_edid(EFI_GUID *guid, XJ_GOP_PROBE_EDID_LIST *list)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    list->status = BS->LocateHandleBuffer(ByProtocol, guid, NULL, &count, &handles);
    list->handles = count;
    if (EFI_ERROR(list->status) || !handles) return;
    for (UINTN i = 0; i < count && list->captured < XJ_GOP_PROBE_EDIDS; ++i)
    {
        struct GopProbeEdidProtocol *edid = NULL;
        EFI_STATUS status = BS->OpenProtocol(handles[i], guid, (void **)&edid, IM, NULL,
                                             EFI_OPEN_PROTOCOL_GET_PROTOCOL);
        if (EFI_ERROR(status) || !edid) continue;
        EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
        status = BS->OpenProtocol(handles[i], &gop_guid, (void **)&gop, IM, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
        XJ_GOP_PROBE_EDID *record = &list->edids[list->captured++];
        record->handle = i;
        record->selected_gop = !EFI_ERROR(status) && gop == GOP;
        record->bytes = edid->size;
        if (!edid->edid) continue;
        record->captured = edid->size > sizeof(record->data) ? sizeof(record->data) : edid->size;
        xmemcpy(record->data, edid->edid, record->captured);
    }
    BS->FreePool(handles);
}

static int gop_probe_can_restore_entry(void)
{
    const XJ_GOP_PROBE_STATE *entry = &GopProbe.entry;
    const XJ_GOP_PROBE_STATE current = gop_probe_state();
    if (!entry->framebuffer || current.framebuffer != entry->framebuffer || !entry->width || !entry->height ||
        entry->stride < entry->width || entry->format > PixelBlueGreenRedReserved8BitPerColor ||
        entry->index == current.index || entry->index >= GOP->Mode->MaxMode) return 0;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = BS->LocateHandleBuffer(ByProtocol, &boot_installer_pci_io_guid, NULL, &count, &handles);
    if (EFI_ERROR(status) || !handles) return 0;
    unsigned matches = 0;
    for (UINTN i = 0; i < count; ++i)
    {
        BOOT_INSTALLER_PCI_IO *pci = NULL;
        status = BS->OpenProtocol(handles[i], &boot_installer_pci_io_guid, (void **)&pci, IM, NULL,
                                  EFI_OPEN_PROTOCOL_GET_PROTOCOL);
        if (EFI_ERROR(status) || !pci || !pci->get_location || !pci->read_config) continue;
        UINTN segment = 0, bus = 0, device = 0, function = 0;
        status = pci->get_location(pci, &segment, &bus, &device, &function);
        if (EFI_ERROR(status) || segment || bus || device != 2 || function) continue;

        // EfiPciIoWidthUint32. Compare the tested VGA function, stepping and
        // aperture with the framebuffer returned by the active GOP.
        UINT32 config[8];
        status = pci->read_config(pci, 2, 0, sizeof(config) / sizeof(config[0]), config);
        if (EFI_ERROR(status) || config[0] != 0x59168086 || (config[2] & 0xff0000ff) != 0x03000002 ||
            !(config[1] & 2)) continue;
        const UINT32 type = config[6] & 7U;
        if (type != 0 && type != 4) continue;
        const UINT64 aperture = ((type == 4 ? (UINT64)config[7] : 0) << 32) | (config[6] & ~15U);
        if (entry->framebuffer == aperture) ++matches;
    }
    BS->FreePool(handles);
    return matches == 1;
}

static void gop_probe_select(unsigned int width, unsigned int height, int restore_entry)
{
    if (restore_entry)
    {
        width = GopProbe.entry.width;
        height = GopProbe.entry.height;
    }
    GopProbe.version = XJ_GOP_PROBE_VERSION;
    GopProbe.before_set = gop_probe_state();
    GopProbe.requested_width = width;
    GopProbe.requested_height = height;
    GopProbe.max_modes = GOP->Mode->MaxMode;
    for (UINT32 i = 0; i < GopProbe.max_modes; ++i)
    {
        // Log a bounded list; keep searching for the bootloader's requested
        // resolution even if the firmware exposes more modes than fit.
        XJ_GOP_PROBE_MODE extra = {0};
        if (i >= XJ_GOP_PROBE_MODES && !width) break;
        XJ_GOP_PROBE_MODE *mode = i < XJ_GOP_PROBE_MODES ? &GopProbe.modes[GopProbe.captured_modes++] : &extra;
        unsigned long long bytes = 0;
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
        mode->query_status = GOP->QueryMode(GOP, i, &bytes, &info);
        if (EFI_ERROR(mode->query_status)) continue;
        if (!info || bytes < sizeof(*info))
            mode->query_status = EFI_COMPROMISED_DATA;
        else
        {
            mode->width = info->HorizontalResolution;
            mode->height = info->VerticalResolution;
            mode->stride = info->PixelsPerScanLine;
            mode->format = info->PixelFormat;
            const int matches_entry = i == GopProbe.entry.index && mode->stride == GopProbe.entry.stride &&
                                      mode->format == GopProbe.entry.format;
            if (width && mode->width == width && mode->height == height && (!restore_entry || matches_entry))
            {
                ++GopProbe.set_attempts;
                mode->set_attempted = 1;
                mode->set_status = GOP->SetMode(GOP, i);
                GopProbe.last_set_index = i;
                GopProbe.last_set_status = mode->set_status;
            }
        }
        if (info) BS->FreePool(info);
    }
    GopProbe.handoff = gop_probe_state();
    gop_probe_edid(&gop_probe_active_edid, &GopProbe.active);
    gop_probe_edid(&gop_probe_discovered_edid, &GopProbe.discovered);
}
