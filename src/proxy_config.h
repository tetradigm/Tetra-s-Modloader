#ifndef TML_PROXY_CONFIG_H
#define TML_PROXY_CONFIG_H

#if defined(TML_PROXY_VERSION)
    #define TML_PROXY_NAME_A      "version"
    #define TML_PROXY_DLL_NAME_A  "version.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (version.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"version.dll"
    #endif
#elif defined(TML_PROXY_WINMM)
    #define TML_PROXY_NAME_A      "winmm"
    #define TML_PROXY_DLL_NAME_A  "winmm.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (winmm.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"winmm.dll"
    #endif
#elif defined(TML_PROXY_DINPUT8)
    #define TML_PROXY_NAME_A      "dinput8"
    #define TML_PROXY_DLL_NAME_A  "dinput8.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (dinput8.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"dinput8.dll"
    #endif
#elif defined(TML_PROXY_DXGI)
    #define TML_PROXY_NAME_A      "dxgi"
    #define TML_PROXY_DLL_NAME_A  "dxgi.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (dxgi.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"dxgi.dll"
    #endif
#elif defined(TML_PROXY_XINPUT1_3)
    #define TML_PROXY_NAME_A      "xinput1_3"
    #define TML_PROXY_DLL_NAME_A  "xinput1_3.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (xinput1_3.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"xinput1_3.dll"
    #endif
#elif defined(TML_PROXY_XINPUT1_4)
    #define TML_PROXY_NAME_A      "xinput1_4"
    #define TML_PROXY_DLL_NAME_A  "xinput1_4.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (xinput1_4.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"xinput1_4.dll"
    #endif
#elif defined(TML_PROXY_XINPUT9_1_0)
    #define TML_PROXY_NAME_A      "xinput9_1_0"
    #define TML_PROXY_DLL_NAME_A  "xinput9_1_0.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (xinput9_1_0.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"xinput9_1_0.dll"
    #endif
#elif defined(TML_PROXY_DSOUND)
    #define TML_PROXY_NAME_A      "dsound"
    #define TML_PROXY_DLL_NAME_A  "dsound.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (dsound.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"dsound.dll"
    #endif
#elif defined(TML_PROXY_MSIMG32)
    #define TML_PROXY_NAME_A      "msimg32"
    #define TML_PROXY_DLL_NAME_A  "msimg32.dll"
    #define TML_PROXY_FILE_DESC_A "TxtModLoader (msimg32.dll proxy)"
    #ifndef RC_INVOKED
        #define TML_PROXY_DLL_NAME_W L"msimg32.dll"
    #endif
#else
    #error "One of TML_PROXY_VERSION, TML_PROXY_WINMM, TML_PROXY_DINPUT8, TML_PROXY_DXGI, TML_PROXY_XINPUT1_3, TML_PROXY_XINPUT1_4, TML_PROXY_XINPUT9_1_0, TML_PROXY_DSOUND, or TML_PROXY_MSIMG32 must be defined."
#endif

#endif /* TML_PROXY_CONFIG_H */
