/* HyperWin's stand-in for the driver's PCI resource classes. Written for this tree; nothing here comes
 * from upstream's viogpu_pci.cpp or viogpu_pci.h. The HyperWin GPU is an ACPI node (ACPI\HWGP0001) with no
 * PCI function behind it, so every bar is empty and there are no message interrupts. The names and
 * method signatures are the ones the rest of the driver calls. */
#pragma once

#define REDHAT_PCI_VENDOR_ID 0x1AF4

class CPciBar
{
  public:
    ULONGLONG GetSize() { return 0; }
    bool IsPortSpace() { return false; }
    PHYSICAL_ADDRESS GetPA()
    {
        PHYSICAL_ADDRESS none = {};
        return none;
    }
    PVOID GetVA(PDXGKRNL_INTERFACE) { return nullptr; }
    void Unmap(PDXGKRNL_INTERFACE) {}
};

class CPciResources
{
  public:
    bool Init(PDXGKRNL_INTERFACE, PCM_RESOURCE_LIST) { return true; }
    ULONGLONG GetBarSize(UINT) { return 0; }
    USHORT GetInterruptFlags() { return 0; }
    BOOLEAN IsMSIEnabled() { return FALSE; }
    CPciBar *GetPciBar(UINT) { return &m_Bar; }
    PVOID GetMappedAddress(UINT, ULONG) { return nullptr; }

  private:
    CPciBar m_Bar;
};

class IVioGpuPCI
{
  public:
    virtual PDXGKRNL_INTERFACE GetDxgkInterface() = 0;
    virtual CPciResources *GetPciResources() = 0;
    virtual BOOLEAN IsMSIEnabled() = 0;
};

NTSTATUS MapFrameBuffer(_In_ PHYSICAL_ADDRESS PhysicalAddress, _In_ ULONG Length, _Outptr_result_bytebuffer_(Length) VOID **VirtualAddress);
NTSTATUS UnmapFrameBuffer(_In_reads_bytes_(Length) VOID *VirtualAddress, _In_ ULONG Length);
