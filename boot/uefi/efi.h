/* Minimal UEFI definitions for the MOS loader (UEFI Specification 2.x, the subset used).
 * Compiled for <arch>-unknown-windows, so function pointers use the UEFI calling convention
 * (Microsoft x64 on x86_64, AAPCS64 on AArch64). Unused members are declared as void*. */
#ifndef MOS_EFI_H
#define MOS_EFI_H
#include <stdint.h>
#include <stddef.h>

typedef uint64_t EFI_STATUS;
typedef void* EFI_HANDLE;
typedef uint16_t CHAR16;
typedef uint64_t UINTN;

#define EFI_SUCCESS 0
#define EFI_ERROR(s) ((int64_t)(s) < 0)
#define EFI_BUFFER_TOO_SMALL (0x8000000000000000ull | 5)
#define EFI_NOT_FOUND (0x8000000000000000ull | 14)

typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision, HeaderSize, CRC32, Reserved;
} EFI_TABLE_HEADER;

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    void* Reset;
    EFI_STATUS (*OutputString)(struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* self, const CHAR16* s);
    void* rest[8];
} EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

/* memory */
enum {
    EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData, EfiBootServicesCode, EfiBootServicesData,
    EfiRuntimeServicesCode, EfiRuntimeServicesData, EfiConventionalMemory, EfiUnusableMemory,
    EfiACPIReclaimMemory, EfiACPIMemoryNVS, EfiMemoryMappedIO, EfiMemoryMappedIOPortSpace, EfiPalCode,
    EfiPersistentMemory,
};
enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };

typedef struct {
    uint32_t Type;
    uint32_t pad;
    uint64_t PhysicalStart, VirtualStart, NumberOfPages, Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void* RaiseTPL;
    void* RestoreTPL;
    EFI_STATUS (*AllocatePages)(int type, int memtype, UINTN pages, uint64_t* addr);
    EFI_STATUS (*FreePages)(uint64_t addr, UINTN pages);
    EFI_STATUS (*GetMemoryMap)(UINTN* size, EFI_MEMORY_DESCRIPTOR* map, UINTN* key, UINTN* desc_size, uint32_t* desc_ver);
    EFI_STATUS (*AllocatePool)(int memtype, UINTN size, void** out);
    EFI_STATUS (*FreePool)(void* p);
    void* CreateEvent;
    void* SetTimer;
    void* WaitForEvent;
    void* SignalEvent;
    void* CloseEvent;
    void* CheckEvent;
    void* InstallProtocolInterface;
    void* ReinstallProtocolInterface;
    void* UninstallProtocolInterface;
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE h, const EFI_GUID* guid, void** iface);
    void* Reserved;
    void* RegisterProtocolNotify;
    void* LocateHandle;
    void* LocateDevicePath;
    void* InstallConfigurationTable;
    void* LoadImage;
    void* StartImage;
    void* Exit;
    void* UnloadImage;
    EFI_STATUS (*ExitBootServices)(EFI_HANDLE image, UINTN map_key);
    void* GetNextMonotonicCount;
    EFI_STATUS (*Stall)(UINTN microseconds);
    EFI_STATUS (*SetWatchdogTimer)(UINTN timeout, uint64_t code, UINTN size, CHAR16* data);
    void* ConnectController;
    void* DisconnectController;
    void* OpenProtocol;
    void* CloseProtocol;
    void* OpenProtocolInformation;
    void* ProtocolsPerHandle;
    EFI_STATUS (*LocateHandleBuffer)(UINTN search_type, const EFI_GUID* protocol, void* key, UINTN* count,
                                     EFI_HANDLE** handles);
    EFI_STATUS (*LocateProtocol)(const EFI_GUID* guid, void* registration, void** iface);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_GUID VendorGuid;
    void* VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    CHAR16* FirmwareVendor;
    uint32_t FirmwareRevision;
    EFI_HANDLE ConsoleInHandle;
    void* ConIn;
    EFI_HANDLE ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* ConOut;
    EFI_HANDLE StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* StdErr;
    void* RuntimeServices;
    EFI_BOOT_SERVICES* BootServices;
    UINTN NumberOfTableEntries;
    EFI_CONFIGURATION_TABLE* ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t Revision;
    EFI_HANDLE ParentHandle;
    EFI_SYSTEM_TABLE* SystemTable;
    EFI_HANDLE DeviceHandle;
    void* FilePath;
    void* Reserved;
    uint32_t LoadOptionsSize;
    void* LoadOptions;
    void* ImageBase;
    uint64_t ImageSize;
} EFI_LOADED_IMAGE_PROTOCOL;

/* files */
#define EFI_FILE_MODE_READ 1ull
typedef struct EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*Open)(struct EFI_FILE_PROTOCOL* self, struct EFI_FILE_PROTOCOL** out, const CHAR16* name,
                       uint64_t mode, uint64_t attributes);
    EFI_STATUS (*Close)(struct EFI_FILE_PROTOCOL* self);
    void* Delete;
    EFI_STATUS (*Read)(struct EFI_FILE_PROTOCOL* self, UINTN* size, void* buf);
    void* Write;
    void* GetPosition;
    void* SetPosition;
    EFI_STATUS (*GetInfo)(struct EFI_FILE_PROTOCOL* self, const EFI_GUID* type, UINTN* size, void* buf);
} EFI_FILE_PROTOCOL;

typedef struct {
    uint64_t Size, FileSize, PhysicalSize;
    uint8_t times[48];
    uint64_t Attribute;
    CHAR16 FileName[1];
} EFI_FILE_INFO;

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*OpenVolume)(struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* self, EFI_FILE_PROTOCOL** root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

/* graphics */
enum { PixelRedGreenBlueReserved8BitPerColor, PixelBlueGreenRedReserved8BitPerColor, PixelBitMask, PixelBltOnly };

typedef struct {
    uint32_t Version;
    uint32_t HorizontalResolution, VerticalResolution;
    uint32_t PixelFormat;
    uint32_t PixelMask[4];
    uint32_t PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t MaxMode, Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* Info;
    UINTN SizeOfInfo;
    uint64_t FrameBufferBase;
    UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
    EFI_STATUS (*QueryMode)(struct EFI_GRAPHICS_OUTPUT_PROTOCOL* self, uint32_t mode, UINTN* size,
                            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION** info);
    EFI_STATUS (*SetMode)(struct EFI_GRAPHICS_OUTPUT_PROTOCOL* self, uint32_t mode);
    void* Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE* Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

/* block I/O and device paths (whole-disk access for the RAM-disk copy of the root fs) */
enum { ByProtocol = 2 };
typedef struct {
    uint32_t MediaId;
    uint8_t RemovableMedia, MediaPresent, LogicalPartition, ReadOnly, WriteCaching;
    uint32_t BlockSize;
    uint32_t IoAlign;
    uint64_t LastBlock;
} EFI_BLOCK_IO_MEDIA;

typedef struct EFI_BLOCK_IO_PROTOCOL {
    uint64_t Revision;
    EFI_BLOCK_IO_MEDIA* Media;
    void* Reset;
    EFI_STATUS (*ReadBlocks)(struct EFI_BLOCK_IO_PROTOCOL* self, uint32_t media_id, uint64_t lba, UINTN size, void* buf);
    void* WriteBlocks;
    void* FlushBlocks;
} EFI_BLOCK_IO_PROTOCOL;

typedef struct {
    uint8_t Type, SubType;
    uint8_t Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

#endif
