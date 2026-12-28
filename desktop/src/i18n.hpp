#pragma once

#include <cstddef>
#include <format>
#include <string>
#include <string_view>

namespace upix::i18n {

enum class Locale {
    En = 0,
    ZhCn = 1,
};

enum class LangPref {
    Auto = 0,
    ZhCn = 1,
    En = 2,
};

enum class Key {
    // Top bar / window
    TabWorkbench = 0,
    TabModels,
    TabHost,
    TabSettings,
    TabTipWorkbench,
    TabTipModels,
    TabTipHost,
    TabTipSettings,
    BackendTipGpu,
    BackendTipCpu,
    ThemeToggleTip,
    WinMinimize,
    WinRestore,
    WinMaximize,
    WinClose,

    // Common UI & scenes
    CommonConfirmQ,
    CommonConfirmClearQ,
    CommonClear,
    CommonReset,
    CommonCurrent,
    CommonRecommended,
    CommonAuto,
    CommonFollow,
    CommonDirectory,
    CommonOpenDir,
    CommonOpenImage,
    CommonCopyImage,
    CommonRevealFile,
    SceneAll,
    SceneAnime,
    ScenePhoto,
    SceneGeneral,
    SceneRestore,
    SceneVideo,
    SceneGame,

    // Settings
    SettingsSecEngine,
    SettingsComputeDevice,
    SettingsComputeDeviceSub,
    SettingsGpuDevice,
    SettingsGpuDeviceSub,
    SettingsGpuDeviceDisabledSub,
    SettingsTileSize,
    SettingsTileSizeSub,
    SettingsTtaMode,
    SettingsTtaModeSub,
    SettingsDaemonTitle,
    SettingsDaemonSub,
    SettingsIdleTime,
    SettingsIdleTimeSub,
    SettingsIdleTimeDisabledSub,
    SettingsIdle5m,
    SettingsIdle15m,
    SettingsIdle30m,
    SettingsIdleNever,
    SettingsSecEncoding,
    SettingsDefaultFmt,
    SettingsDefaultFmtSub,
    SettingsDefaultQuality,
    SettingsDefaultQualitySub,
    SettingsDefaultQualityPngSub,
    SettingsDefaultQualityLosslessSub,
    SettingsPngCompression,
    SettingsWebpLossless,
    SettingsWebpEffort,
    SettingsChroma,
    SettingsChromaSub,
    SettingsEncodeSpeed,
    SettingsEncodeSpeedSub,
    SettingsSpeedFine,
    SettingsSpeedBalanced,
    SettingsSpeedFast,
    SettingsRecursive,
    SettingsRecursiveSub,
    SettingsForce,
    SettingsForceSub,
    SettingsSecAppearance,
    SettingsLanguage,
    SettingsLanguageSub,
    SettingsLangAuto,
    SettingsLangZhCn,
    SettingsLangEn,
    SettingsTheme,
    SettingsThemeSub,
    SettingsThemeDark,
    SettingsThemeLight,
    SettingsReduceMotion,
    SettingsReduceMotionSub,
    SettingsSecDiagnostics,
    SettingsDiagLogsTitle,
    SettingsDiagLogsSub,
    SettingsDiagCopy,
    SettingsDiagOpenDir,
    SettingsDiagRecentFmt,
    SettingsDiagLogsEmpty,
    SettingsSecAbout,
    SettingsModelsDir,
    SettingsModelsDirSub,

    // Models
    ModelsTitle,
    ModelsImport,
    ModelsRefresh,
    ModelsSourceLabel,
    ModelsSearchHint,
    ModelsClearFilters,
    ModelsDownloadingBanner,
    ModelsEmptyFiltered,
    ModelsEmptyCatalog,
    ModelsCatalogErrTitle,
    ModelsCatalogErrBannerTitle,
    ModelsRetry,
    ModelsSwitchSource,
    ModelsImportLocal,
    ModelsCloseBanner,
    ModelsCancel,
    ModelsCancelDownload,
    ToastDismissTip,
    ModelsDelete,
    ModelsDeleteCurrentTip,
    ModelsBusyDownloadingTip,
    ModelsDownload,
    ModelsStandalone,
    ModelsGroupInstalled,
    ModelsGroupAvailable,
    ModelsProbeText,
    ModelsFilterPick,
    ModelsPickBadge,
    ModelsOptions,

    // Workbench
    WbCompareOrigDims,
    WbCompareOrig,
    WbCompareSplit,
    WbCompareSideBySide,
    WbCompareLens,
    WbCompareHoldOrig,
    WbCompareHoldTip,
    WbCompareModeTip,
    WbDropTitle,
    WbSelectImages,
    WbSelectFolder,
    WbIncludeSubfolders,
    WbZoomFit,
    WbZoomPixel,
    WbPhaseCancelling,
    WbPhaseInferringFmt,
    WbPhasePreparing,
    WbStatsTileEtaFmt,
    WbStatsTileFmt,
    WbErrMissingModelTitle,
    WbErrFailedTitle,
    WbErrUnknownMsg,
    WbErrSelectModel,
    WbErrRetry,
    WbErrDismiss,
    WbErrRetryItem,
    WbErrRetryFailedFmt,
    WbSkippedNoticeFmt,
    WbSkippedNotice,
    WbSkippedOutputExistsNotice,
    DockAddImage,
    DockQueued,
    DockDone,
    DockFailed,
    DockSummaryFailedFmt,
    DockRemoveImage,
    DockNavHintTip,
    PickerManageModels,
    PickerClearSearch,
    PickerCloseEsc,
    InspectorSecPreset,
    InspectorPresetModified,
    InspectorPresetBuiltin,
    InspectorPresetNone,
    InspectorPresetSave,
    InspectorPresetSaveAs,
    InspectorPresetDeleteTip,
    InspectorPresetNameHint,
    InspectorPresetErrEmpty,
    InspectorPresetErrDuplicate,
    InspectorSecModel,
    InspectorSecOutput,
    InspectorOutputSize,
    InspectorSizeNative,
    InspectorSizeScale,
    InspectorSizeCustom,
    InspectorWidth,
    InspectorHeight,
    InspectorLockAspect,
    InspectorDoubleUpscale,
    InspectorSizeLimitExceeded,
    InspectorQuality,
    InspectorFollowOrigDir,
    InspectorFilenameTemplate,
    InspectorFilenameTemplateHint,
    InspectorOverwritePolicy,
    InspectorPolicyOverwrite,
    InspectorPolicySkip,
    InspectorPolicyRename,
    InspectorOverwriteInPlace,
    InspectorOverwriteOrig,
    InspectorFmtLockedTip,
    InspectorBackupOrig,
    InspectorCtaCancel,
    InspectorCtaAddImageFirst,
    InspectorCtaSelectModelFirst,
    InspectorCtaRerun,
    InspectorCtaForceRerun,
    InspectorCtaOverwriteRerun,
    InspectorCtaRetryFailedFmt,
    InspectorCtaResume,
    InspectorCtaStart,

    // Host / Remote
    HostFingerprint,
    HostEndpoint,
    HostQrIdleHint,
    HostStopped,
    HostStart,
    HostStop,
    HostCopied,
    HostCopyFp,
    HostPortLockedTip,
    HostTrustedTitle,
    HostNoTrustedHint,
    HostTrustedBadge,
    HostRemoveDevice,
    HostLogTitle,
    HostLogWaiting,
    HostPairHeading,
    HostPairBody,
    HostPairDeny,
    HostPairAllow,
    HostTrustedFallbackName,

    // Notices / Status / Errors / Daemon / Host logs / Fixtures
    NoticeClipboardEmpty,
    NoticeImageCopied,
    NoticeCopyImageFailed,
    NoticeDiagCopied,
    NoticeJobRunning,
    NoticeNoImagesInDir,
    NoticeIgnoredFilesFmt,
    StatusImageCountFmt,
    StatusPending,
    StatusInferring,
    StatusDoneFmt,
    StatusBatchDone,
    StatusSkipped,
    StatusFailed,
    StatusError,
    StatusCancelled,
    StatusDone,
    StatusMissingModel,
    JobErrMissingModelFmt,
    JobErrMissingModelDetail,
    JobErrReadDir,
    JobErrInferFailed,
    JobErrInferDetail,
    JobPartialFailureSummaryFmt,
    ModelsImporting,
    ModelsImportFailed,
    ModelsDownloadingFmt,
    ModelsNotFoundRemoteFmt,
    ModelsDownloadPctFmt,
    ModelsDownloadCancelledFmt,
    ModelsDownloadFailedFmt,
    DaemonReady,
    DaemonStopped,
    DaemonStopping,
    DaemonStarting,
    DaemonStartFailedFmt,
    HostLogStartingFmt,
    HostStartFailedFmt,
    HostLogListeningFmt,
    HostLogPairReqFmt,
    HostErrRuntimeFmt,
    HostErrStartException,
    HostLogStopped,
    HostLogPairAllowedFmt,
    HostLogPairDeniedFmt,
    FixtureErrOutOfVram,
    FixtureErrVramAlloc,
    FixtureMissingModelHint,
    FixtureHostLogCodecSummary,
    FixtureHostLogCodecDetail,
    FixtureHostLogTaskSummary,
    FixtureHostLogTaskDetail,

    // Animated GIF / WebP parity
    AnimPillFmt,
    AnimPillDimsFmt,
    AnimFrameReadoutFmt,
    AnimPlayTip,
    AnimPauseTip,
    AnimPrevFrameTip,
    AnimNextFrameTip,
    AnimLoopTip,
    AnimAllFramesHintFmt,
    AnimFlattenWarnFmt,
    AnimSwitchFormatBtnFmt,
    AnimFallbackBanner,
    StatusStaticFallback,
    NoticeStaticFallback,

    KEY_COUNT
};

constexpr std::size_t key_count() noexcept {
    return static_cast<std::size_t>(Key::KEY_COUNT);
}

// Parse and normalize language preference strings ("auto" | "zh-CN" | "en").
LangPref parse_lang_pref(std::string_view value) noexcept;
const char* lang_pref_id(LangPref pref) noexcept;

// Normalize BCP-47 / POSIX locale tags into ZhCn or En.
// Supports colon-separated priority lists (e.g., LANGUAGE="fr:zh_CN:en").
Locale normalize_bcp47(std::string_view tag) noexcept;

// Detect locale from POSIX env vars using an injectable lookup function (for testing).
using EnvLookupFn = const char* (*)(const char* name, void* user);
Locale detect_os_locale_from_env(EnvLookupFn lookup, void* user = nullptr) noexcept;

// Detect the host desktop OS preferred locale (Windows / macOS / Linux POSIX).
Locale detect_os_locale() noexcept;

// Resolve effective locale for a preference.
Locale resolve_locale(LangPref pref) noexcept;

// Active runtime preference & locale (thread-safe).
void set_preference(LangPref pref) noexcept;
void set_preference(std::string_view pref_id) noexcept;
LangPref preference() noexcept;
Locale current_locale() noexcept;

// Lookup static UTF-8 translation pointer for current or specified locale.
const char* tr(Key key) noexcept;
const char* tr_for(Locale loc, Key key) noexcept;

// Format a localized pattern with std::vformat.
template <typename... Args>
inline std::string fmt(Key key, Args&&... args) {
    return std::vformat(tr(key), std::make_format_args(args...));
}

} // namespace upix::i18n
