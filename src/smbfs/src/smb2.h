// smb2.h — SMB2/3 protocol constants [MS-SMB2], NTSTATUS values [MS-ERREF],
// information classes and attributes [MS-FSCC], access masks [MS-DTYP].
#pragma once

#include <cstdint>

namespace userzfs::smb {

// --- commands (MS-SMB2 2.2.1) ---
enum Command : uint16_t {
    kNegotiate = 0, kSessionSetup = 1, kLogoff = 2, kTreeConnect = 3, kTreeDisconnect = 4, kCreate = 5,
    kClose = 6, kFlush = 7, kRead = 8, kWrite = 9, kLock = 10, kIoctl = 11, kCancel = 12, kEcho = 13,
    kQueryDirectory = 14, kChangeNotify = 15, kQueryInfo = 16, kSetInfo = 17, kOplockBreak = 18,
    kCommandCount = 19
};

constexpr uint32_t kSmb2Magic = 0x424d53fe;     // 0xFE 'S' 'M' 'B'
constexpr uint32_t kTransformMagic = 0x424d53fd;
constexpr uint32_t kCompressMagic = 0x424d53fc;
constexpr uint32_t kSmb1Magic = 0x424d53ff;
constexpr size_t kHeaderSize = 64;

// header flags
constexpr uint32_t kFlagServerToRedir = 0x1, kFlagAsync = 0x2, kFlagRelated = 0x4, kFlagSigned = 0x8,
                   kFlagPriorityMask = 0x70, kFlagDfs = 0x10000000, kFlagReplay = 0x20000000;

// dialects
constexpr uint16_t kDialect202 = 0x0202, kDialect210 = 0x0210, kDialect300 = 0x0300, kDialect302 = 0x0302,
                   kDialect311 = 0x0311, kDialectWildcard = 0x02ff;

// negotiate security mode / capabilities
constexpr uint16_t kSigningEnabled = 0x1, kSigningRequired = 0x2;
constexpr uint32_t kCapDfs = 0x1, kCapLeasing = 0x2, kCapLargeMtu = 0x4, kCapMultiChannel = 0x8,
                   kCapPersistentHandles = 0x10, kCapDirectoryLeasing = 0x20, kCapEncryption = 0x40,
                   kCapNotifications = 0x80;

// negotiate contexts
constexpr uint16_t kCtxPreauth = 1, kCtxEncryption = 2, kCtxCompression = 3, kCtxNetname = 5, kCtxTransport = 6,
                   kCtxRdma = 7, kCtxSigning = 8, kCtxPosix = 0x100;
constexpr uint16_t kHashSha512 = 1;
constexpr uint16_t kCipherAes128Ccm = 1, kCipherAes128Gcm = 2, kCipherAes256Ccm = 3, kCipherAes256Gcm = 4;
constexpr uint16_t kSignHmacSha256 = 0, kSignAesCmac = 1, kSignAesGmac = 2;

// session flags
constexpr uint16_t kSessionIsGuest = 0x1, kSessionIsNull = 0x2, kSessionEncryptData = 0x4;
constexpr uint8_t kSessionSetupBinding = 0x1;

// tree connect
constexpr uint8_t kShareTypeDisk = 1, kShareTypePipe = 2, kShareTypePrint = 3;
constexpr uint32_t kShareFlagManualCaching = 0, kShareFlagNoCaching = 0x30, kShareFlagEncryptData = 0x8000,
                   kShareFlagAccessBasedEnum = 0x800;
constexpr uint32_t kShareCapDfs = 0x8, kShareCapContinuous = 0x10, kShareCapScaleout = 0x20,
                   kShareCapCluster = 0x40, kShareCapAsymmetric = 0x80;

// create
constexpr uint8_t kOplockNone = 0, kOplockII = 1, kOplockExclusive = 8, kOplockBatch = 9, kOplockLease = 0xff;
constexpr uint32_t kDispSupersede = 0, kDispOpen = 1, kDispCreate = 2, kDispOpenIf = 3, kDispOverwrite = 4,
                   kDispOverwriteIf = 5;
constexpr uint32_t kActionSuperseded = 0, kActionOpened = 1, kActionCreated = 2, kActionOverwritten = 3;
constexpr uint32_t kOptDirectory = 0x1, kOptWriteThrough = 0x2, kOptSequential = 0x4, kOptNoIntermediateBuffering = 0x8,
                   kOptNonDirectory = 0x40, kOptNoEaKnowledge = 0x200, kOptRandomAccess = 0x800,
                   kOptDeleteOnClose = 0x1000, kOptOpenByFileId = 0x2000, kOptOpenForBackup = 0x4000,
                   kOptOpenReparsePoint = 0x200000, kOptOpenNoRecall = 0x400000;
constexpr uint32_t kShareRead = 1, kShareWrite = 2, kShareDelete = 4;

// access mask (MS-DTYP 2.4.3, MS-SMB2 2.2.13.1)
constexpr uint32_t kFileReadData = 0x1, kFileWriteData = 0x2, kFileAppendData = 0x4, kFileReadEa = 0x8,
                   kFileWriteEa = 0x10, kFileExecute = 0x20, kFileDeleteChild = 0x40, kFileReadAttributes = 0x80,
                   kFileWriteAttributes = 0x100, kDelete = 0x10000, kReadControl = 0x20000, kWriteDac = 0x40000,
                   kWriteOwner = 0x80000, kSynchronize = 0x100000, kAccessSystemSecurity = 0x1000000,
                   kMaximumAllowed = 0x2000000, kGenericAll = 0x10000000, kGenericExecute = 0x20000000,
                   kGenericWrite = 0x40000000, kGenericRead = 0x80000000;
constexpr uint32_t kFileAllAccess = 0x001f01ff;
constexpr uint32_t kFileGenericRead = 0x00120089, kFileGenericWrite = 0x00120116, kFileGenericExecute = 0x001200a0;
constexpr uint32_t kWriteAccessMask = kFileWriteData | kFileAppendData | kFileWriteEa | kFileWriteAttributes |
                                      kDelete | kWriteDac | kWriteOwner | kFileDeleteChild;

// close
constexpr uint16_t kClosePostQueryAttrib = 0x1;

// read/write
constexpr uint8_t kReadUnbuffered = 0x1;
constexpr uint32_t kWriteThrough = 0x1;

// lock
constexpr uint32_t kLockShared = 0x1, kLockExclusive = 0x2, kLockUnlock = 0x4, kLockFailImmediately = 0x10;

// query directory
constexpr uint8_t kRestartScans = 0x1, kReturnSingleEntry = 0x2, kIndexSpecified = 0x4, kReopen = 0x10;

// change notify
constexpr uint16_t kWatchTree = 0x1;
constexpr uint32_t kNotifyFileName = 0x1, kNotifyDirName = 0x2, kNotifyAttributes = 0x4, kNotifySize = 0x8,
                   kNotifyLastWrite = 0x10, kNotifyLastAccess = 0x20, kNotifyCreation = 0x40, kNotifyEa = 0x80,
                   kNotifySecurity = 0x100, kNotifyStreamName = 0x200, kNotifyStreamSize = 0x400,
                   kNotifyStreamWrite = 0x800;
constexpr uint32_t kActionAdded = 1, kActionRemoved = 2, kActionModified = 3, kActionRenamedOld = 4,
                   kActionRenamedNew = 5, kActionAddedStream = 6, kActionRemovedStream = 7,
                   kActionModifiedStream = 8;

// query/set info
constexpr uint8_t kInfoFile = 1, kInfoFilesystem = 2, kInfoSecurity = 3, kInfoQuota = 4;

// file information classes (MS-FSCC 2.4)
enum FileInfoClass : uint8_t {
    kFileDirectoryInformation = 1, kFileFullDirectoryInformation = 2, kFileBothDirectoryInformation = 3,
    kFileBasicInformation = 4, kFileStandardInformation = 5, kFileInternalInformation = 6,
    kFileEaInformation = 7, kFileAccessInformation = 8, kFileNameInformation = 9, kFileRenameInformation = 10,
    kFileLinkInformation = 11, kFileNamesInformation = 12, kFileDispositionInformation = 13,
    kFilePositionInformation = 14, kFileFullEaInformation = 15, kFileModeInformation = 16,
    kFileAlignmentInformation = 17, kFileAllInformation = 18, kFileAllocationInformation = 19,
    kFileEndOfFileInformation = 20, kFileAlternateNameInformation = 21, kFileStreamInformation = 22,
    kFilePipeInformation = 23, kFilePipeLocalInformation = 24, kFilePipeRemoteInformation = 25,
    kFileCompressionInformation = 28, kFileNetworkOpenInformation = 34, kFileAttributeTagInformation = 35,
    kFileIdBothDirectoryInformation = 37, kFileIdFullDirectoryInformation = 38,
    kFileValidDataLengthInformation = 39, kFileShortNameInformation = 40,
    kFileNormalizedNameInformation = 48, kFileIdInformation = 59, kFileIdExtdDirectoryInformation = 60,
    kFileDispositionInformationEx = 64, kFileRenameInformationEx = 65, kFileStatInformation = 68,
    kFileCaseSensitiveInformation = 71,
};

// filesystem information classes (MS-FSCC 2.5)
enum FsInfoClass : uint8_t {
    kFsVolumeInformation = 1, kFsLabelInformation = 2, kFsSizeInformation = 3, kFsDeviceInformation = 4,
    kFsAttributeInformation = 5, kFsControlInformation = 6, kFsFullSizeInformation = 7,
    kFsObjectIdInformation = 8, kFsSectorSizeInformation = 11,
};

// security information (MS-SMB2 2.2.37)
constexpr uint32_t kOwnerSecurity = 0x1, kGroupSecurity = 0x2, kDaclSecurity = 0x4, kSaclSecurity = 0x8,
                   kLabelSecurity = 0x10, kAttributeSecurity = 0x20, kScopeSecurity = 0x40,
                   kBackupSecurity = 0x10000;

// filesystem attribute flags (MS-FSCC 2.5.1)
constexpr uint32_t kFsCaseSensitiveSearch = 0x1, kFsCasePreservedNames = 0x2, kFsUnicodeOnDisk = 0x4,
                   kFsPersistentAcls = 0x8, kFsFileCompression = 0x10, kFsVolumeQuotas = 0x20,
                   kFsSupportsSparseFiles = 0x40, kFsSupportsReparsePoints = 0x80,
                   kFsSupportsObjectIds = 0x10000, kFsSupportsEncryption = 0x20000,
                   kFsNamedStreams = 0x40000, kFsReadOnlyVolume = 0x80000, kFsSupportsHardLinks = 0x400000,
                   kFsSupportsExtendedAttributes = 0x800000, kFsSupportsOpenByFileId = 0x1000000,
                   kFsSupportsUsnJournal = 0x2000000, kFsSupportsBlockRefcounting = 0x8000000;

// IOCTL/FSCTL codes
constexpr uint32_t kFsctlDfsGetReferrals = 0x00060194, kFsctlDfsGetReferralsEx = 0x000601b0,
                   kFsctlPipePeek = 0x0011400c, kFsctlPipeWait = 0x00110018, kFsctlPipeTransceive = 0x0011c017,
                   kFsctlSrvCopychunk = 0x001440f2, kFsctlSrvEnumerateSnapshots = 0x00144064,
                   kFsctlSrvRequestResumeKey = 0x00140078, kFsctlSrvReadHash = 0x001441bb,
                   kFsctlSrvCopychunkWrite = 0x001480f2, kFsctlLmrRequestResiliency = 0x001401d4,
                   kFsctlQueryNetworkInterfaceInfo = 0x001401fc, kFsctlSetReparsePoint = 0x000900a4,
                   kFsctlGetReparsePoint = 0x000900a8, kFsctlDeleteReparsePoint = 0x000900ac,
                   kFsctlCreateOrGetObjectId = 0x000900c0, kFsctlGetObjectId = 0x0009009c,
                   kFsctlSetSparse = 0x000900c4, kFsctlSetZeroData = 0x000980c8,
                   kFsctlQueryAllocatedRanges = 0x000940cf, kFsctlFileLevelTrim = 0x00098208,
                   kFsctlValidateNegotiateInfo = 0x00140204, kFsctlDuplicateExtentsToFile = 0x00098344,
                   kFsctlGetCompression = 0x0009003c, kFsctlSetCompression = 0x0009c040,
                   kFsctlGetIntegrityInformation = 0x0009027c, kFsctlQueryFileRegions = 0x00090284,
                   kFsctlFilesystemGetStatistics = 0x00090060, kFsctlGetNtfsVolumeData = 0x00090064,
                   kFsctlIsVolumeDirty = 0x00090078, kFsctlQueryOnDiskVolumeInfo = 0x0009013c;
constexpr uint32_t kIoctlIsFsctl = 0x1;

// NTSTATUS
namespace st {
constexpr uint32_t kSuccess = 0x00000000, kPending = 0x00000103, kNotifyCleanup = 0x0000010b,
                   kNotifyEnumDir = 0x0000010c, kBufferOverflow = 0x80000005, kNoMoreFiles = 0x80000006,
                   kStoppedOnSymlink = 0x8000002d, kUnsuccessful = 0xc0000001, kNotImplemented = 0xc0000002,
                   kInvalidInfoClass = 0xc0000003, kInfoLengthMismatch = 0xc0000004, kInvalidHandle = 0xc0000008,
                   kInvalidParameter = 0xc000000d, kNoSuchFile = 0xc000000f, kInvalidDeviceRequest = 0xc0000010,
                   kEndOfFile = 0xc0000011, kMoreProcessingRequired = 0xc0000016, kNoMemory = 0xc0000017,
                   kAccessDenied = 0xc0000022, kBufferTooSmall = 0xc0000023, kObjectTypeMismatch = 0xc0000024,
                   kObjectNameInvalid = 0xc0000033, kObjectNameNotFound = 0xc0000034,
                   kObjectNameCollision = 0xc0000035, kObjectPathInvalid = 0xc0000039,
                   kObjectPathNotFound = 0xc000003a, kObjectPathSyntaxBad = 0xc000003b,
                   kSharingViolation = 0xc0000043, kQuotaExceeded = 0xc0000044, kEaTooLarge = 0xc0000050,
                   kNonexistentEaEntry = 0xc0000051, kNoEasOnFile = 0xc0000052, kFileLockConflict = 0xc0000054,
                   kLockNotGranted = 0xc0000055, kDeletePending = 0xc0000056, kPrivilegeNotHeld = 0xc0000061,
                   kWrongPassword = 0xc000006a, kLogonFailure = 0xc000006d, kInvalidOwner = 0xc000005a,
                   kInvalidSid = 0xc0000078, kInvalidAcl = 0xc0000077, kInvalidSecurityDescr = 0xc0000079,
                   kRangeNotLocked = 0xc000007e, kDiskFull = 0xc000007f, kInsufficientResources = 0xc000009a,
                   kMediaWriteProtected = 0xc00000a2, kPipeNotAvailable = 0xc00000ac,
                   kInvalidPipeState = 0xc00000ad, kPipeBusy = 0xc00000ae, kPipeDisconnected = 0xc00000b0,
                   kPipeClosing = 0xc00000b1, kFileIsADirectory = 0xc00000ba, kNotSupported = 0xc00000bb,
                   kNetworkNameDeleted = 0xc00000c9, kBadNetworkName = 0xc00000cc,
                   kRequestNotAccepted = 0xc00000d0, kNotSameDevice = 0xc00000d4, kPipeEmpty = 0xc00000d9,
                   kInvalidOplockProtocol = 0xc00000e3, kUnexpectedIoError = 0xc00000e9,
                   kDirectoryNotEmpty = 0xc0000101, kNotADirectory = 0xc0000103, kNameTooLong = 0xc0000106,
                   kCancelled = 0xc0000120, kCannotDelete = 0xc0000121, kFileDeleted = 0xc0000123,
                   kFileClosed = 0xc0000128, kInvalidLevel = 0xc0000148, kPipeBroken = 0xc000014b,
                   kFileTooLarge = 0xc0000904, kInvalidDeviceState = 0xc0000184,
                   kUserSessionDeleted = 0xc0000203, kInsuffServerResources = 0xc0000205,
                   kNotFound = 0xc0000225, kNotAReparsePoint = 0xc0000275, kFsDriverRequired = 0xc000019c,
                   kNetworkSessionExpired = 0xc000035c, kObjectIdNotFound = 0xc00002f0,
                   kAccountRestriction = 0xc000006e, kNoSuchUser = 0xc0000064, kIoTimeout = 0xc00000b5,
                   kInvalidEaName = 0x80000013, kEaListInconsistent = 0x80000014, kInvalidSystemService = 0xc000001c,
                   kAccessDeniedEncryption = 0xc0000022, kNotifyEnumDirStatus = 0x0000010c,
                   kDuplicateObjectId = 0xc000022a,
                   kInvalidLockRange = 0xc00001a1, kInvalidViewSize = 0xc000001f;
}

} // namespace userzfs::smb
