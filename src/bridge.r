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
    #if !defined(HENJI_PIPL_ZH_CN)
        #include "PIUtilities.r"
    #endif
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
    #if defined(HENJI_PIPL_ZH_CN)
        // Exact 7-byte placeholder patched after Cnvtpipl into GBK (CP936) bytes
        // for Simplified Chinese menu display under LANG_CHINESE/SUBLANG_CHINESE_SIMPLIFIED.
        Name { "XXXX AI" },
    #else
        Name { plugInName },
        #if Macintosh
            ZStringName { "$$$/HenjiAI/Menu/Name=\0xE7\0x97\0x95\0xE8\0xBF\0xB9 AI" },
        #endif
    #endif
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

#if !defined(HENJI_PIPL_ZH_CN)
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

// Export module invoked only via scripting.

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
#endif
