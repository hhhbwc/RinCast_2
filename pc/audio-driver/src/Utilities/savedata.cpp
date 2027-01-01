/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    savedata.cpp

Abstract:

    Implementation of Simple Audio Sample data saving class.

    To save the playback data to disk, this class maintains a circular data
    buffer, associated frame structures and worker items to save frames to
    disk.
    Each frame structure represents a portion of buffer. When that portion
    of frame is full, a workitem is scheduled to save it to disk.
--*/
#pragma warning (disable : 4127)
#pragma warning (disable : 26165)

#include "definitions.h"
#include "savedata.h"
#include <ntstrsafe.h>   // This is for using RtlStringcbPrintf

#define SAVEDATA_POOLTAG  'TDVS'
#define SAVEDATA_POOLTAG1 '1DVS'
#define SAVEDATA_POOLTAG2 '2DVS'
#define SAVEDATA_POOLTAG3 '3DVS'
#define SAVEDATA_POOLTAG4 '4DVS'
#define SAVEDATA_POOLTAG5 '5DVS'
#define SAVEDATA_POOLTAG6 '6DVS'
#define SAVEDATA_POOLTAG7 '7DVS'

//=============================================================================
// Defines
//=============================================================================
#define RIFF_TAG                    0x46464952;
#define WAVE_TAG                    0x45564157;
#define FMT__TAG                    0x20746D66;
#define DATA_TAG                    0x61746164;

#define DEFAULT_FRAME_COUNT         4
#define DEFAULT_FRAME_SIZE          PAGE_SIZE * 4 
#define DEFAULT_BUFFER_SIZE         DEFAULT_FRAME_SIZE * DEFAULT_FRAME_COUNT

#define DEFAULT_FILE_FOLDER1        L"\\DriverData\\Audio_Samples"
#define DEFAULT_FILE_FOLDER2        L"\\DriverData\\Audio_Samples\\SimpleAudioSample"
#define DEFAULT_FILE_NAME           L"\\DriverData\\Audio_Samples\\SimpleAudioSample\\STREAM"
#define OFFLOAD_FILE_NAME           L"OFFLOAD"
#define HOST_FILE_NAME              L"HOST"

#define MAX_WORKER_ITEM_COUNT       15

//=============================================================================
// Statics
//=============================================================================
ULONG CSaveData::m_ulStreamId = 0;
KSPIN_LOCK CSaveData::m_WorkItemsLock;

#pragma code_seg("PAGE")
//=============================================================================
// CSaveData
//=============================================================================

//=============================================================================
CSaveData::CSaveData()
:   m_pDataBuffer(NULL),
    m_FileHandle(NULL),
    m_ulFrameCount(DEFAULT_FRAME_COUNT),
    m_ulBufferSize(DEFAULT_BUFFER_SIZE),
    m_ulFrameSize(DEFAULT_FRAME_SIZE),
    m_ulBufferOffset(0),
    m_ulFrameIndex(0),
    m_fFrameUsed(NULL),
    m_waveFormat(NULL),
    m_pFilePtr(NULL),
    m_fWriteDisabled(FALSE),
    m_bInitialized(FALSE)
{
    PAGED_CODE();

    m_FileHeader.dwRiff           = RIFF_TAG;
    m_FileHeader.dwFileSize       = 0;
    m_FileHeader.dwWave           = WAVE_TAG;
    m_FileHeader.dwFormat         = FMT__TAG;
    m_FileHeader.dwFormatLength   = sizeof(WAVEFORMATEX);

    m_DataHeader.dwData           = DATA_TAG;
    m_DataHeader.dwDataLength     = 0;

    RtlZeroMemory(&m_FileName, sizeof(m_FileName));
    RtlZeroMemory(&m_objectAttributes, sizeof(m_objectAttributes));
    KeInitializeSpinLock(&m_FrameInUseSpinLock);
} // CSaveData

//=============================================================================
CSaveData::~CSaveData()
{
    PAGED_CODE();

    DPF_ENTER(("[CSaveData::~CSaveData]"));

    // Drain any outstanding save-frame workers before tearing down the
    // buffers and members that those workers reference.
    WaitAllWorkItems();

    // Update the wave header in data file with real file size.
    //
    if(m_pFilePtr)
    {
        ULONG64 fileSize = (m_pFilePtr->QuadPart > 0) ? (ULONG64)m_pFilePtr->QuadPart : 0;
        ULONG64 headerSize = (ULONG64)sizeof(m_FileHeader) +
                             m_FileHeader.dwFormatLength +
                             (ULONG64)sizeof(m_DataHeader);

        m_FileHeader.dwFileSize =
            (fileSize >= 2 * sizeof(DWORD)) ? (DWORD)(fileSize - 2 * sizeof(DWORD)) : 0;
        m_DataHeader.dwDataLength =
            (fileSize >= headerSize) ? (DWORD)(fileSize - headerSize) : 0;

        if (STATUS_SUCCESS == KeWaitForSingleObject
            (
                &m_FileSync,
                Executive,
                KernelMode,
                FALSE,
                NULL
            ))
        {
            if (NT_SUCCESS(FileOpen(FALSE)))
            {
                FileWriteHeader();

                FileClose();
            }

            KeReleaseMutex(&m_FileSync, FALSE);
        }
    }

    if (m_waveFormat)
    {
        ExFreePoolWithTag(m_waveFormat, SAVEDATA_POOLTAG1);
        m_waveFormat = NULL;
    }

    if (m_fFrameUsed)
    {
        ExFreePoolWithTag(m_fFrameUsed, SAVEDATA_POOLTAG2);
        m_fFrameUsed = NULL;
        // NOTE : Do not release m_pFilePtr.
    }

    if (m_FileName.Buffer)
    {
        ExFreePoolWithTag(m_FileName.Buffer, SAVEDATA_POOLTAG3);
        m_FileName.Buffer = NULL;
    }

    if (m_pDataBuffer)
    {
        ExFreePoolWithTag(m_pDataBuffer, SAVEDATA_POOLTAG4);
        m_pDataBuffer = NULL;
    }
} // CSaveData

//=============================================================================
void
CSaveData::DestroyWorkItems
(
    void
)
{
    PAGED_CODE();

    if (m_pWorkItems)
    {
        for (int i = 0; i < MAX_WORKER_ITEM_COUNT; i++)
        {
            if (m_pWorkItems[i].WorkItem!=NULL)
            {
                IoFreeWorkItem(m_pWorkItems[i].WorkItem);
                m_pWorkItems[i].WorkItem = NULL;
            }
        }
        ExFreePoolWithTag(m_pWorkItems, SAVEDATA_POOLTAG);
        m_pWorkItems = NULL;
    }

} // DestroyWorkItems

//=============================================================================
void
CSaveData::Disable
(
    _In_ BOOL                  fDisable
)
{
    PAGED_CODE();

    m_fWriteDisabled = fDisable;
} // Disable

//=============================================================================
NTSTATUS
CSaveData::FileClose(void)
{
    PAGED_CODE();

    NTSTATUS                    ntStatus = STATUS_SUCCESS;

    if (m_FileHandle)
    {
        ntStatus = ZwClose(m_FileHandle);
        m_FileHandle = NULL;
    }

    return ntStatus;
} // FileClose

//=============================================================================
NTSTATUS
CSaveData::FileOpen
(
    _In_  BOOL                  fOverWrite
)
{
    PAGED_CODE();

    NTSTATUS                    ntStatus = STATUS_SUCCESS;
    IO_STATUS_BLOCK             ioStatusBlock;

    if( FALSE == m_bInitialized )
    {
        return STATUS_UNSUCCESSFUL;
    }

    if(!m_FileHandle)
    {
        ntStatus =
            ZwCreateFile
            (
                &m_FileHandle,
                GENERIC_WRITE | SYNCHRONIZE,
                &m_objectAttributes,
                &ioStatusBlock,
                NULL,
                FILE_ATTRIBUTE_NORMAL,
                0,
                fOverWrite ? FILE_OVERWRITE_IF : FILE_OPEN_IF,
                FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                NULL,
                0
            );
        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_TERSE, ("[CSaveData::FileOpen : Error opening data file]"));
        }
    }

    return ntStatus;
} // FileOpen

//=============================================================================
NTSTATUS
CSaveData::FileWrite
(
    _In_reads_bytes_(ulDataSize)    PBYTE   pData,
    _In_                            ULONG   ulDataSize
)
{
    PAGED_CODE();

    ASSERT(pData);
    ASSERT(m_pFilePtr);

    NTSTATUS                    ntStatus;

    if (m_FileHandle)
    {
        IO_STATUS_BLOCK         ioStatusBlock;

        ntStatus = ZwWriteFile( m_FileHandle,
                                NULL,
                                NULL,
                                NULL,
                                &ioStatusBlock,
                                pData,
                                ulDataSize,
                                m_pFilePtr,
                                NULL);

        if (NT_SUCCESS(ntStatus))
        {
            ASSERT(ioStatusBlock.Information == ulDataSize);

            m_pFilePtr->QuadPart += ulDataSize;
        }
        else
        {
            DPF(D_TERSE, ("[CSaveData::FileWrite : WriteFileError]"));
        }
    }
    else
    {
        DPF(D_TERSE, ("[CSaveData::FileWrite : File not open]"));
        ntStatus = STATUS_INVALID_HANDLE;
    }

    return ntStatus;
} // FileWrite

//=============================================================================
NTSTATUS
CSaveData::FileWriteHeader(void)
{
    PAGED_CODE();

    NTSTATUS                    ntStatus;

    if (m_FileHandle && m_waveFormat)
    {
        IO_STATUS_BLOCK         ioStatusBlock;

        m_pFilePtr->QuadPart = 0;

        m_FileHeader.dwFormatLength = (m_waveFormat->wFormatTag == WAVE_FORMAT_PCM) ?
                                        sizeof( PCMWAVEFORMAT ) :
                                        sizeof( WAVEFORMATEX ) + m_waveFormat->cbSize;

        ntStatus = ZwWriteFile( m_FileHandle,
                                NULL,
                                NULL,
                                NULL,
                                &ioStatusBlock,
                                &m_FileHeader,
                                sizeof(m_FileHeader),
                                m_pFilePtr,
                                NULL);
        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_TERSE, ("[CSaveData::FileWriteHeader : Write File Header Error]"));
            return ntStatus;
        }

        m_pFilePtr->QuadPart += sizeof(m_FileHeader);

        ntStatus = ZwWriteFile( m_FileHandle,
                                NULL,
                                NULL,
                                NULL,
                                &ioStatusBlock,
                                m_waveFormat,
                                m_FileHeader.dwFormatLength,
                                m_pFilePtr,
                                NULL);
        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_TERSE, ("[CSaveData::FileWriteHeader : Write Format Error]"));
            return ntStatus;
        }

        m_pFilePtr->QuadPart += m_FileHeader.dwFormatLength;

        ntStatus = ZwWriteFile( m_FileHandle,
                                NULL,
                                NULL,
                                NULL,
                                &ioStatusBlock,
                                &m_DataHeader,
                                sizeof(m_DataHeader),
                                m_pFilePtr,
                                NULL);
        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_TERSE, ("[CSaveData::FileWriteHeader : Write Data Header Error]"));
            return ntStatus;
        }

        m_pFilePtr->QuadPart += sizeof(m_DataHeader);
    }
    else
    {
        DPF(D_TERSE, ("[CSaveData::FileWriteHeader : File not open]"));
        ntStatus = STATUS_INVALID_HANDLE;
    }

    return ntStatus;
} // FileWriteHeader
NTSTATUS
CSaveData::SetDeviceObject
(
    _In_  PDEVICE_OBJECT        DeviceObject
)
{
    PAGED_CODE();

    ASSERT(DeviceObject);

    NTSTATUS                    ntStatus = STATUS_SUCCESS;
    
    m_pDeviceObject = DeviceObject;
    return ntStatus;
}

PDEVICE_OBJECT
CSaveData::GetDeviceObject
(
    void
)
{
    PAGED_CODE();

    return m_pDeviceObject;
}

#pragma code_seg()
//=============================================================================
PSAVEWORKER_PARAM
CSaveData::GetNewWorkItem
(
    void
)
{
    if (m_pWorkItems == NULL)
    {
        return NULL;
    }

    PSAVEWORKER_PARAM pParam = NULL;
    KIRQL oldIrql;

    KeAcquireSpinLock(&m_WorkItemsLock, &oldIrql);

    for (int i = 0; i < MAX_WORKER_ITEM_COUNT; i++)
    {
        if (m_pWorkItems[i].WorkItem == NULL)
        {
            continue;
        }

        if (0 == m_pWorkItems[i].InUse)
        {
            m_pWorkItems[i].InUse = 1;
            KeResetEvent(&m_pWorkItems[i].EventDone);
            pParam = &m_pWorkItems[i];
            break;
        }
    }

    KeReleaseSpinLock(&m_WorkItemsLock, oldIrql);
    return pParam;
} // GetNewWorkItem
#pragma code_seg("PAGE")

//=============================================================================
NTSTATUS
CSaveData::Initialize
(
)
{
    PAGED_CODE();

    NTSTATUS            ntStatus = STATUS_SUCCESS;
    WCHAR               szTemp[MAX_PATH];
    size_t              cLen = 0;   
    IO_STATUS_BLOCK     ioStatusBlock = {0};
    HANDLE              fileHandle;
    OBJECT_ATTRIBUTES   objectAttributes;
    UNICODE_STRING      fileName;

    DPF_ENTER(("[CSaveData::Initialize]"));

    InterlockedIncrement((LONG*)&m_ulStreamId);

    RtlInitUnicodeString(&fileName, DEFAULT_FILE_FOLDER1);
    InitializeObjectAttributes(
            &objectAttributes,
            &fileName,
            OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
            NULL,
            NULL);

    // Create the folder.
    ntStatus = ZwCreateFile(
            &fileHandle,
            0,
            &objectAttributes,
            &ioStatusBlock,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            0,
            FILE_OPEN_IF,
            FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
            NULL,
            0);

    if (NT_SUCCESS(ntStatus))
    {
        ZwClose(fileHandle);
        fileHandle = NULL;

        RtlInitUnicodeString(&fileName, DEFAULT_FILE_FOLDER2);
        InitializeObjectAttributes(
                &objectAttributes,
                &fileName,
                OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                NULL,
                NULL);

        // Create the folder.
        ntStatus = ZwCreateFile(
                &fileHandle,
                0,
                &objectAttributes,
                &ioStatusBlock,
                NULL,
                FILE_ATTRIBUTE_NORMAL,
                0,
                FILE_OPEN_IF,
                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                NULL,
                0);

        if (NT_SUCCESS(ntStatus))
        {
            ZwClose(fileHandle);
            fileHandle = NULL;
        }
    }

    if (NT_SUCCESS(ntStatus))
    {
        // Allocate data file name.
        //
        RtlStringCchPrintfW(szTemp, MAX_PATH, L"%s_%s_%d.wav", DEFAULT_FILE_NAME, HOST_FILE_NAME, m_ulStreamId);
        m_FileName.Length = 0;
        ntStatus = RtlStringCchLengthW (szTemp, sizeof(szTemp)/sizeof(szTemp[0]), &cLen);
    }

    if (NT_SUCCESS(ntStatus))
    {
        m_FileName.MaximumLength = (USHORT)((cLen * sizeof(WCHAR)) + sizeof(WCHAR));//convert to wchar and add room for NULL
        m_FileName.Buffer = (PWSTR)
            ExAllocatePool2
            (
                POOL_FLAG_PAGED,
                m_FileName.MaximumLength,
                SAVEDATA_POOLTAG3
            );
        if (!m_FileName.Buffer)
        {
            DPF(D_TERSE, ("[Could not allocate memory for FileName]"));
            ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    // Allocate memory for data buffer.
    //
    if (NT_SUCCESS(ntStatus))
    {
        RtlStringCbCopyW(m_FileName.Buffer, m_FileName.MaximumLength, szTemp);
        m_FileName.Length = (USHORT)wcslen(m_FileName.Buffer) * sizeof(WCHAR);
        DPF(D_BLAB, ("[New DataFile -- %S", m_FileName.Buffer));

        m_pDataBuffer = (PBYTE)
            ExAllocatePool2
            (
                POOL_FLAG_NON_PAGED,
                m_ulBufferSize,
                SAVEDATA_POOLTAG4
            );
        if (!m_pDataBuffer)
        {
            DPF(D_TERSE, ("[Could not allocate memory for Saving Data]"));
            ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    // Allocate memory for frame usage flags and m_pFilePtr.
    //
    if (NT_SUCCESS(ntStatus))
    {
        m_fFrameUsed = (PBOOL)
            ExAllocatePool2
            (
                POOL_FLAG_NON_PAGED,
                m_ulFrameCount * sizeof(BOOL) +
                sizeof(LARGE_INTEGER),
                SAVEDATA_POOLTAG2
            );
        if (!m_fFrameUsed)
        {
            DPF(D_TERSE, ("[Could not allocate memory for frame flags]"));
            ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    // Initialize the spinlock to synchronize access to the frames
    // (initialized in the constructor so WaitAllWorkItems is safe even if
    // Initialize() was never called).
    //
    // Initialize the file mutex
    //
    KeInitializeMutex( &m_FileSync, 1 ) ;

    // Open the data file.
    //
    if (NT_SUCCESS(ntStatus))
    {
        // m_fFrameUsed has additional memory to hold m_pFilePtr
        //
        m_pFilePtr = (PLARGE_INTEGER)
            (((PBYTE) m_fFrameUsed) + m_ulFrameCount * sizeof(BOOL));

        // Create data file.
        InitializeObjectAttributes
        (
            &m_objectAttributes,
            &m_FileName,
            OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
            NULL,
            NULL
        );

        m_bInitialized = TRUE;

        // Write wave header information to data file.
        ntStatus = KeWaitForSingleObject
            (
                &m_FileSync,
                Executive,
                KernelMode,
                FALSE,
                NULL
            );

        if (STATUS_SUCCESS == ntStatus)
        {
            ntStatus = FileOpen(TRUE);
            if (NT_SUCCESS(ntStatus))
            {
                ntStatus = FileWriteHeader();

                FileClose();
            }

            KeReleaseMutex( &m_FileSync, FALSE );
        }
    }

    return ntStatus;
} // Initialize

//=============================================================================
NTSTATUS
CSaveData::InitializeWorkItems
(
    _In_  PDEVICE_OBJECT        DeviceObject
)
{
    PAGED_CODE();

    ASSERT(DeviceObject);

    NTSTATUS                    ntStatus = STATUS_SUCCESS;

    DPF_ENTER(("[CSaveData::InitializeWorkItems]"));

    if (m_pWorkItems != NULL)
    {
        return ntStatus;
    }

    KeInitializeSpinLock(&m_WorkItemsLock);

    m_pWorkItems = (PSAVEWORKER_PARAM)
        ExAllocatePool2
        (
            POOL_FLAG_NON_PAGED,
            sizeof(SAVEWORKER_PARAM) * MAX_WORKER_ITEM_COUNT,
            SAVEDATA_POOLTAG
        );
    if (m_pWorkItems)
    {
        RtlZeroMemory(m_pWorkItems, sizeof(SAVEWORKER_PARAM) * MAX_WORKER_ITEM_COUNT);

        for (int i = 0; i < MAX_WORKER_ITEM_COUNT; i++)
        {

            m_pWorkItems[i].WorkItem = IoAllocateWorkItem(DeviceObject);
            if(m_pWorkItems[i].WorkItem == NULL)
            {
              DestroyWorkItems();
              return STATUS_INSUFFICIENT_RESOURCES;
            }
            m_pWorkItems[i].InUse = 0;
            KeInitializeEvent
            (
                &m_pWorkItems[i].EventDone,
                NotificationEvent,
                TRUE
            );
        }
    }
    else
    {
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
    }

    return ntStatus;
} // InitializeWorkItems

//=============================================================================
#pragma code_seg()
IO_WORKITEM_ROUTINE SaveFrameWorkerCallback;

VOID
SaveFrameWorkerCallback
(
    _In_        PDEVICE_OBJECT         pDeviceObject, 
    _In_opt_    PVOID                  Context
)
{
    UNREFERENCED_PARAMETER(pDeviceObject);

    ASSERT(Context);

    PSAVEWORKER_PARAM           pParam = (PSAVEWORKER_PARAM) Context;
    PCSaveData                  pSaveData;
    
    if (NULL == pParam)
    {
        // This is completely unexpected, assert here.
        //
        ASSERT(pParam);
        return;
    }

    DPF(D_VERBOSE, ("[SaveFrameWorkerCallback], %d", pParam->ulFrameNo));

    ASSERT(pParam->pSaveData);
    ASSERT(pParam->pSaveData->m_fFrameUsed);

    if (pParam->WorkItem)
    {
        pSaveData = pParam->pSaveData;

        if (STATUS_SUCCESS == KeWaitForSingleObject
            (
                &pSaveData->m_FileSync,
                Executive,
                KernelMode,
                FALSE,
                NULL
            ))
        {
            if (NT_SUCCESS(pSaveData->FileOpen(FALSE)))
            { 
                pSaveData->FileWrite(pParam->pData, pParam->ulDataSize);
                pSaveData->FileClose();
            }

            KeReleaseMutex( &pSaveData->m_FileSync, FALSE );
        }

        InterlockedExchange( (LONG *)&(pSaveData->m_fFrameUsed[pParam->ulFrameNo]), FALSE );
    }

    // Release the slot and signal completion under the work-item lock so a
    // waiter that observes EventDone cannot race with this worker touching
    // pParam, and so a concurrent GetNewWorkItem cannot reset the event before
    // this worker finishes signalling.
    KIRQL oldIrql;
    KeAcquireSpinLock(&CSaveData::m_WorkItemsLock, &oldIrql);
    pParam->InUse = 0;
    KeSetEvent(&pParam->EventDone, 0, FALSE);
    KeReleaseSpinLock(&CSaveData::m_WorkItemsLock, oldIrql);
} // SaveFrameWorkerCallback

#pragma code_seg("PAGE")

//=============================================================================
NTSTATUS
CSaveData::SetDataFormat
(
    _In_ PKSDATAFORMAT          pDataFormat
)
{
    PAGED_CODE();
    NTSTATUS                    ntStatus = STATUS_SUCCESS;
 
    DPF_ENTER(("[CSaveData::SetDataFormat]"));

    ASSERT(pDataFormat);

    PWAVEFORMATEX pwfx = NULL;

    if (IsEqualGUIDAligned(pDataFormat->Specifier,
        KSDATAFORMAT_SPECIFIER_DSOUND))
    {
        pwfx =
            &(((PKSDATAFORMAT_DSOUND) pDataFormat)->BufferDesc.WaveFormatEx);
    }
    else if (IsEqualGUIDAligned(pDataFormat->Specifier,
        KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
    {
        pwfx = &((PKSDATAFORMAT_WAVEFORMATEX) pDataFormat)->WaveFormatEx;
    }

    if (pwfx)
    {
        ULONG       pwfxOffset = (ULONG)((PBYTE)pwfx - (PBYTE)pDataFormat);
        ULONG       copySize;
        PWAVEFORMATEX newFormat;

        // Validate the fixed header before dereferencing any WAVEFORMATEX
        // fields of the source format.
        if ((pDataFormat->FormatSize < pwfxOffset) ||
            ((pDataFormat->FormatSize - pwfxOffset) < sizeof(PCMWAVEFORMAT)))
        {
            return STATUS_INVALID_PARAMETER;
        }

        if (pwfx->wFormatTag == WAVE_FORMAT_PCM)
        {
            copySize = sizeof(PCMWAVEFORMAT);
        }
        else
        {
            if ((pDataFormat->FormatSize - pwfxOffset) < sizeof(WAVEFORMATEX))
            {
                return STATUS_INVALID_PARAMETER;
            }

            copySize = sizeof(WAVEFORMATEX) + pwfx->cbSize;
            if ((pDataFormat->FormatSize - pwfxOffset) < copySize)
            {
                return STATUS_INVALID_PARAMETER;
            }
        }

        newFormat = (PWAVEFORMATEX)
            ExAllocatePool2
            (
                POOL_FLAG_NON_PAGED,
                copySize,
                SAVEDATA_POOLTAG1
            );

        if (newFormat == NULL)
        {
            ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        }
        else
        {
            RtlCopyMemory(newFormat, pwfx, copySize);

            if (m_waveFormat)
            {
                ExFreePoolWithTag(m_waveFormat, SAVEDATA_POOLTAG1);
            }
            m_waveFormat = newFormat;
        }
    }
    return ntStatus;
} // SetDataFormat

//=============================================================================
#pragma code_seg()
NTSTATUS
CSaveData::SetMaxWriteSize
(
    _In_ ULONG ulMaxWriteSize
)
{
    NTSTATUS    ntStatus    = STATUS_SUCCESS;
    ULONG       bufferSize  = 0;
    PBYTE       buffer      = NULL;
 
    DPF_ENTER(("[CSaveData::SetMaxWriteSize]"));

    if (ulMaxWriteSize == 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    // 
    // Compute new buffer size.
    //
    ntStatus = RtlULongMult(ulMaxWriteSize, DEFAULT_FRAME_COUNT, &bufferSize);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_TERSE, ("[Could not allocate memory for Saving Data, MaxWriteSize %u is too big]", ulMaxWriteSize));
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    //
    // Alloc memory for buffer.
    //
    buffer = (PBYTE)
        ExAllocatePool2
        (
            POOL_FLAG_NON_PAGED,
            bufferSize,
            SAVEDATA_POOLTAG4
        );
    if (!buffer)
    {
        DPF(D_TERSE, ("[Could not allocate memory for Saving Data]"));
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    //
    // Detach the old buffer under the frame lock so concurrent WriteData calls
    // stop using it, then drain all in-flight work items that may still hold
    // pointers into it before freeing it at PASSIVE_LEVEL.
    //
    {
        PBYTE oldBuffer = NULL;
        KIRQL oldIrql;

        KeAcquireSpinLock(&m_FrameInUseSpinLock, &oldIrql);
        oldBuffer = m_pDataBuffer;
        m_pDataBuffer = NULL;
        m_ulBufferSize = 0;
        m_ulFrameSize = 0;
        KeReleaseSpinLock(&m_FrameInUseSpinLock, oldIrql);

        WaitAllWorkItems();

        if (oldBuffer)
        {
            ExFreePoolWithTag(oldBuffer, SAVEDATA_POOLTAG4);
        }

        KeAcquireSpinLock(&m_FrameInUseSpinLock, &oldIrql);
        m_pDataBuffer = buffer;
        m_ulBufferSize = bufferSize;
        m_ulFrameSize = ulMaxWriteSize;
        m_ulBufferOffset = 0;
        m_ulFrameIndex = 0;
        if (m_fFrameUsed)
        {
            for (ULONG i = 0; i < m_ulFrameCount; i++)
            {
                m_fFrameUsed[i] = FALSE;
            }
        }
        KeReleaseSpinLock(&m_FrameInUseSpinLock, oldIrql);
    }
    
    ntStatus = STATUS_SUCCESS;

Done:
    return ntStatus;
} // SetMaxWriteSize

//=============================================================================
#pragma code_seg("PAGE")
void
CSaveData::ReadData
(
    _Inout_updates_bytes_all_(ulByteCount)  PBYTE   pBuffer,
    _In_                                    ULONG   ulByteCount
)
{
    UNREFERENCED_PARAMETER(pBuffer);
    UNREFERENCED_PARAMETER(ulByteCount);

    PAGED_CODE();

    // Not implemented yet.
} // ReadData

//=============================================================================
#pragma code_seg()
void
CSaveData::SaveFrame
(
    _In_ ULONG                  ulFrameNo,
    _In_ ULONG                  ulDataSize
)
{
    PSAVEWORKER_PARAM           pParam = NULL;

    DPF_ENTER(("[CSaveData::SaveFrame]"));

    pParam = GetNewWorkItem();
    if (pParam)
    {
        pParam->pSaveData = this;
        pParam->ulFrameNo = ulFrameNo;
        pParam->ulDataSize = ulDataSize;
        pParam->pData = m_pDataBuffer + ulFrameNo * m_ulFrameSize;
        IoQueueWorkItem(pParam->WorkItem, SaveFrameWorkerCallback,
                        CriticalWorkQueue, (PVOID)pParam);
    }
    else if (m_fFrameUsed != NULL)
    {
        // The frame was dropped; release the slot so it does not stay stuck.
        InterlockedExchange((LONG *)&(m_fFrameUsed[ulFrameNo]), FALSE);
    }
} // SaveFrame
#pragma code_seg()
//=============================================================================
void
CSaveData::WaitAllWorkItems
(
    void
)
{
    DPF_ENTER(("[CSaveData::WaitAllWorkItems]"));

    if (m_pWorkItems == NULL)
    {
        return;
    }

    // Snapshot the frame state and queue the last partially-filled frame
    // under the frame lock so this cannot race with WriteData/SetMaxWriteSize.
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_FrameInUseSpinLock, &oldIrql);
    if ((m_pDataBuffer != NULL) &&
        (m_fFrameUsed != NULL) &&
        (m_ulFrameSize != 0) &&
        (m_ulBufferOffset > m_ulFrameIndex * m_ulFrameSize))
    {
        ULONG size = m_ulBufferOffset - m_ulFrameIndex * m_ulFrameSize;

        InterlockedExchange((LONG *)&(m_fFrameUsed[m_ulFrameIndex]), TRUE);
        SaveFrame(m_ulFrameIndex, size);

        // Advance to the start of the next frame so a later WaitAllWorkItems()
        // (or subsequent WriteData) does not save the same partial frame twice.
        m_ulFrameIndex = (m_ulFrameIndex + 1) % m_ulFrameCount;
        m_ulBufferOffset = m_ulFrameIndex * m_ulFrameSize;
    }
    KeReleaseSpinLock(&m_FrameInUseSpinLock, oldIrql);
    
    for (int i = 0; i < MAX_WORKER_ITEM_COUNT; i++)
    {
        DPF(D_VERBOSE, ("[Waiting for WorkItem] %d", i));
        KeWaitForSingleObject
        (
            &(m_pWorkItems[i].EventDone),
            Executive,
            KernelMode,
            FALSE,
            NULL
        );
    }

    // Barrier: every worker signals EventDone while holding m_WorkItemsLock
    // (after its last touch of pParam), so completing an acquire/release on
    // that lock guarantees no worker is still inside its critical section.
    KeAcquireSpinLock(&m_WorkItemsLock, &oldIrql);
    KeReleaseSpinLock(&m_WorkItemsLock, oldIrql);
} // WaitAllWorkItems

#pragma code_seg()
//=============================================================================
void
CSaveData::WriteData
(
    _In_reads_bytes_(ulByteCount)   PBYTE   pBuffer,
    _In_                            ULONG   ulByteCount
)
{
    ASSERT(pBuffer);

    BOOL                        fSaveFrame = FALSE;
    ULONG                       ulSaveFrameIndex = 0;
    KIRQL                       oldIrql;

    // If stream writing is disabled, then exit.
    //
    if (m_fWriteDisabled)
    {
        return;
    }

    DPF_ENTER(("[CSaveData::WriteData ulByteCount=%lu]", ulByteCount));

    if( 0 == ulByteCount )
    {
        return;
    }

    // Hold the frame lock across the whole offset update and copy so that
    // concurrent writers and SetMaxWriteSize cannot race on the buffer state.
    // Validity checks and the frame-size clamp run under the lock because
    // SetMaxWriteSize can detach or resize the buffer concurrently.
    KeAcquireSpinLock(&m_FrameInUseSpinLock, &oldIrql);

    if ((m_pDataBuffer == NULL) || (m_fFrameUsed == NULL) || (m_ulFrameSize == 0))
    {
        KeReleaseSpinLock(&m_FrameInUseSpinLock, oldIrql);
        return;
    }

    // The logic below assumes that write size is <= than frame size.
    if (ulByteCount > m_ulFrameSize)
    {
        ulByteCount = m_ulFrameSize;
    }

    if (!m_fFrameUsed[m_ulFrameIndex])
    {
        ULONG ulWriteBytes = ulByteCount;

        if ((m_ulBufferSize - m_ulBufferOffset) < ulWriteBytes)
        {
            ulWriteBytes = m_ulBufferSize - m_ulBufferOffset;
        }

        RtlCopyMemory(m_pDataBuffer + m_ulBufferOffset, pBuffer, ulWriteBytes);
        m_ulBufferOffset += ulWriteBytes;

        // Check to see if we need to save this frame
        if (m_ulBufferOffset >= ((m_ulFrameIndex + 1) * m_ulFrameSize))
        {
            fSaveFrame = TRUE;
        }

        // Loop the buffer, if we reached the end.
        if (m_ulBufferOffset == m_ulBufferSize)
        {
            fSaveFrame = TRUE;
            m_ulBufferOffset = 0;
        }

        if (fSaveFrame)
        {
            InterlockedExchange( (LONG *)&(m_fFrameUsed[m_ulFrameIndex]), TRUE );
            ulSaveFrameIndex = m_ulFrameIndex;
            m_ulFrameIndex = (m_ulFrameIndex + 1) % m_ulFrameCount;
        }

        // Write the left over if the next frame is available.
        if (ulWriteBytes != ulByteCount)
        {
            if (!m_fFrameUsed[m_ulFrameIndex])
            {
                RtlCopyMemory
                (
                    m_pDataBuffer + m_ulBufferOffset,
                    pBuffer + ulWriteBytes,
                    ulByteCount - ulWriteBytes
                );
                
                m_ulBufferOffset += ulByteCount - ulWriteBytes;
            }
            else
            {
                DPF(D_BLAB, ("[Frame overflow, next frame is in use]"));
            }
        }

        if (fSaveFrame)
        {
            SaveFrame(ulSaveFrameIndex, m_ulFrameSize);
        }
    }
    else
    {
        DPF(D_BLAB, ("[Frame %d is in use]", m_ulFrameIndex));
    }
    KeReleaseSpinLock(&m_FrameInUseSpinLock, oldIrql);

} // WriteData

