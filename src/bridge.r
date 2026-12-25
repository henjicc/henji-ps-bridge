#define plugInName          "Henji AI"
#define plugInCopyrightYear "2026"
#define plugInDescription   "Henji AI bridge for Adobe Photoshop."
#define vendorName          "henjicc"

#define plugInSuiteID       'HjBr'
#define plugInClassID       plugInSuiteID
#define plugInEventID       'hjOp'
#define BridgeResourceID    17600

#include "PIDefines.h"
#include "PIResourceDefines.h"
#if defined(__PIWin__)
    #define Rez
    #include "PIGeneral.h"
    #include "PIUtilities.r"
#else
    #include "PIGeneral.r"
    #include "PIUtilities.r"
#endif
#include "PITerminology.h"
#include "PIActions.h"

resource 'PiPL' (BridgeResourceID, plugInName " PiPL", purgeable)
{
    {
    Kind { Actions },
    Name { plugInName "..." },
    ZStringName { "$$$/Henjicc/PSBridge/PluginName=痕迹 AI" },
    Category { vendorName },
    Version { (latestActionsPlugInVersion << 16) | latestActionsPlugInSubVersion },
    Component { 1, "com.henjicc.ps-bridge" },

    #if Macintosh
        #if defined(__arm64__)
            CodeMacARM64 { "AutoPluginMain" },
        #endif
        #if defined(__x86_64__)
            CodeMacIntel64 { "AutoPluginMain" },
        #endif
    #elif MSWindows
        CodeEntryPointWin64 { "AutoPluginMain" },
    #endif

    HasTerminology { plugInClassID, plugInEventID, BridgeResourceID, "com.henjicc.ps-bridge" },
    Persistent {},
    Messages { startupRequired, doesNotPurgeCache, shutdownRequired, acceptProperty },
    }
};

resource 'aete' (BridgeResourceID, plugInName " dictionary", purgeable)
{
    1, 0, english, roman,
    {
    vendorName, "Henji AI", plugInSuiteID, 1, 1,
        {
        plugInName, "Open Henji AI", plugInClassID, plugInEventID,
        NO_REPLY, IMAGE_DIRECT_PARAMETER,
            {}
        },
        {},
        {},
        {}
    }
};

// 只供脚本调用的导出模块。

resource 'PiPL' (BridgeResourceID + 1, "Henji AI Capture PiPL", purgeable)
{
    {
    Kind { Export },
    Name { "Henji AI Capture" },
    Category { "**Hidden**" },
    Version { (latestExportVersion << 16) | latestExportSubVersion },
    Component { 1, "com.henjicc.ps-bridge.capture" },
    #if Macintosh
        #if defined(__arm64__)
            CodeMacARM64 { "ExportMain" },
        #endif
        #if defined(__x86_64__)
            CodeMacIntel64 { "ExportMain" },
        #endif
    #elif MSWindows
        CodeEntryPointWin64 { "ExportMain" },
    #endif
    HasTerminology { 'hjCp', typeNull, BridgeResourceID + 1, "com.henjicc.ps-bridge.capture" },
    SupportedModes
    {
        doesSupportBitmap, doesSupportGrayScale, doesSupportIndexedColor, doesSupportRGBColor,
        doesSupportCMYKColor, doesSupportHSLColor, doesSupportHSBColor, doesSupportMultichannel,
        doesSupportDuotone, doesSupportLABColor
    },
    EnableInfo { "true" },
    }
};

resource 'aete' (BridgeResourceID + 1, "Henji AI Capture dictionary", purgeable)
{
    1, 0, english, roman,
    {
    vendorName, "Henji AI capture", 'hjS1', 1, 1,
        {},
        {
        "Henji AI Capture", 'hjCp', "",
            { "<Inheritance>", keyInherits, classExport, "", flagsSingleProperty },
            {},
        },
        {},
        {}
    }
};
