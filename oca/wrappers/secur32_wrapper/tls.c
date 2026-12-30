/*
 * PROJECT:     One-Core-API
 * LICENSE:     LGPL-2.1-or-later (https://spdx.org/licenses/LGPL-2.1-or-later)
 * PURPOSE:     Route TLS client connections to schannel_wrapper
 *
 * The native Schannel of NT 5.x stops at TLS 1.0, and it knows neither SNI nor
 * elliptic curve or GCM cipher suites, so most servers refuse it. Credentials
 * for outbound Schannel connections come from schannel_wrapper instead, unless
 * the caller needs something that only the native package can do. All other
 * packages, and all server contexts, stay with the native library (securbase).
 *
 * A handle that belongs to schannel_wrapper has dwUpper set to tls_tag. Native
 * handles keep a pointer to the package there, so the two never collide.
 */

#include <stdarg.h>
#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windef.h>
#include <winbase.h>
#include <sspi.h>
#include <schannel.h>
#include <intrin.h>
#include <wine/debug.h>

WINE_DEFAULT_DEBUG_CHANNEL(secur32);

#ifndef SCH_CREDENTIALS_VERSION
#define SCH_CREDENTIALS_VERSION 5 /* Windows 10 */
#endif

static const char tls_tag;
static PSecurityFunctionTableA tls_tableA;
static PSecurityFunctionTableW tls_tableW;

static BOOL is_tls_handle(const SecHandle *handle)
{
    return handle && handle->dwUpper == (ULONG_PTR)&tls_tag;
}

/* Loads schannel_wrapper on first use, without it everything stays native */
static BOOL load_tls(void)
{
    static const WCHAR name[] = L"\\schannel_wrapper.dll";
    static LONG failed;
    WCHAR path[MAX_PATH];
    INIT_SECURITY_INTERFACE_A initA;
    INIT_SECURITY_INTERFACE_W initW;
    PSecurityFunctionTableW tableW;
    HMODULE module;
    UINT len;

    if (tls_tableW) return TRUE;
    if (failed) return FALSE;

    len = GetSystemDirectoryW(path, MAX_PATH);
    if (len && len + sizeof(name) / sizeof(WCHAR) <= MAX_PATH)
    {
        memcpy(path + len, name, sizeof(name));
        module = LoadLibraryW(path);
        if (module)
        {
            initA = (INIT_SECURITY_INTERFACE_A)GetProcAddress(module, "InitSecurityInterfaceA");
            initW = (INIT_SECURITY_INTERFACE_W)GetProcAddress(module, "InitSecurityInterfaceW");
            if (initA && initW && (tls_tableA = initA()) && (tableW = initW()))
            {
                /* Last, because it tells other threads that both are ready */
                InterlockedExchangePointer((void **)&tls_tableW, tableW);
                return TRUE;
            }
        }
    }

    WARN("schannel_wrapper is not available, error %u\n", GetLastError());
    InterlockedExchange(&failed, 1);
    return FALSE;
}

static void *add_protocols(void *auth_data, SCHANNEL_CRED *copy, void *caller)
{
    const SCHANNEL_CRED *cred = auth_data;
    HMODULE wininet, module;

    if (!cred || cred->dwVersion != SCHANNEL_CRED_VERSION) return auth_data;
    if (!(cred->grbitEnabledProtocols & SP_PROT_TLS1_0_CLIENT)) return auth_data;
    if (!(wininet = GetModuleHandleW(L"wininet.dll"))) return auth_data;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            caller, &module) || module != wininet) return auth_data;

    *copy = *cred;
    copy->grbitEnabledProtocols |= SP_PROT_TLS1_1_CLIENT | SP_PROT_TLS1_2_CLIENT;
    return copy;
}

static BOOL want_tls(BOOL is_schannel, ULONG use, const void *auth_data)
{
    const SCHANNEL_CRED *cred = auth_data;

    if (!is_schannel || use != SECPKG_CRED_OUTBOUND) return FALSE;

    if (cred && cred->dwVersion == SCHANNEL_CRED_VERSION)
    {
        /* Client certificates need the native package */
        if (cred->cCreds) return FALSE;
        /* So do callers that insist on the old protocols */
        if (cred->grbitEnabledProtocols &&
            !(cred->grbitEnabledProtocols & (SP_PROT_TLS1_1PLUS_CLIENT | SP_PROT_TLS1_3_CLIENT)))
            return FALSE;
    }
    else if (cred && cred->dwVersion != SCH_CREDENTIALS_VERSION)
        return FALSE;

    return load_tls();
}

SECURITY_STATUS WINAPI tls_AcquireCredentialsHandleW(LPWSTR principal, LPWSTR package, ULONG use, void *logon_id,
    void *auth_data, SEC_GET_KEY_FN get_key, void *get_key_arg, PCredHandle cred, PTimeStamp expiry)
{
    SECURITY_STATUS status;
    SCHANNEL_CRED copy;
    void *tls_data = auth_data;
    BOOL is_schannel = package && (!lstrcmpiW(package, UNISP_NAME_W) || !lstrcmpiW(package, SCHANNEL_NAME_W));

    if (is_schannel) tls_data = add_protocols(auth_data, &copy, _ReturnAddress());

    if (want_tls(is_schannel, use, tls_data))
    {
        status = tls_tableW->AcquireCredentialsHandleW(principal, UNISP_NAME_W, use, logon_id, tls_data,
                                                       get_key, get_key_arg, cred, expiry);
        if (status == SEC_E_OK) cred->dwUpper = (ULONG_PTR)&tls_tag;
        if (status != SEC_E_UNSUPPORTED_FUNCTION) return status;
    }
    return AcquireCredentialsHandleW(principal, package, use, logon_id, auth_data, get_key, get_key_arg, cred, expiry);
}

SECURITY_STATUS WINAPI tls_AcquireCredentialsHandleA(LPSTR principal, LPSTR package, ULONG use, void *logon_id,
    void *auth_data, SEC_GET_KEY_FN get_key, void *get_key_arg, PCredHandle cred, PTimeStamp expiry)
{
    SECURITY_STATUS status;
    SCHANNEL_CRED copy;
    void *tls_data = auth_data;
    BOOL is_schannel = package && (!lstrcmpiA(package, UNISP_NAME_A) || !lstrcmpiA(package, SCHANNEL_NAME_A));

    if (is_schannel) tls_data = add_protocols(auth_data, &copy, _ReturnAddress());

    if (want_tls(is_schannel, use, tls_data))
    {
        status = tls_tableA->AcquireCredentialsHandleA(principal, UNISP_NAME_A, use, logon_id, tls_data,
                                                       get_key, get_key_arg, cred, expiry);
        if (status == SEC_E_OK) cred->dwUpper = (ULONG_PTR)&tls_tag;
        if (status != SEC_E_UNSUPPORTED_FUNCTION) return status;
    }
    return AcquireCredentialsHandleA(principal, package, use, logon_id, auth_data, get_key, get_key_arg, cred, expiry);
}

SECURITY_STATUS WINAPI tls_InitializeSecurityContextW(PCredHandle cred, PCtxtHandle ctx, LPWSTR target, ULONG req,
    ULONG reserved1, ULONG data_rep, PSecBufferDesc input, ULONG reserved2, PCtxtHandle new_ctx,
    PSecBufferDesc output, ULONG *attr, PTimeStamp expiry)
{
    SECURITY_STATUS status;

    if (!is_tls_handle(ctx ? ctx : cred))
        return InitializeSecurityContextW(cred, ctx, target, req, reserved1, data_rep, input, reserved2,
                                          new_ctx, output, attr, expiry);

    status = tls_tableW->InitializeSecurityContextW(cred, ctx, target, req, reserved1, data_rep, input, reserved2,
                                                    new_ctx, output, attr, expiry);
    /* Only the first call fails without a context */
    if (new_ctx && (ctx || SUCCEEDED(status))) new_ctx->dwUpper = (ULONG_PTR)&tls_tag;
    return status;
}

SECURITY_STATUS WINAPI tls_InitializeSecurityContextA(PCredHandle cred, PCtxtHandle ctx, LPSTR target, ULONG req,
    ULONG reserved1, ULONG data_rep, PSecBufferDesc input, ULONG reserved2, PCtxtHandle new_ctx,
    PSecBufferDesc output, ULONG *attr, PTimeStamp expiry)
{
    SECURITY_STATUS status;

    if (!is_tls_handle(ctx ? ctx : cred))
        return InitializeSecurityContextA(cred, ctx, target, req, reserved1, data_rep, input, reserved2,
                                          new_ctx, output, attr, expiry);

    status = tls_tableA->InitializeSecurityContextA(cred, ctx, target, req, reserved1, data_rep, input, reserved2,
                                                    new_ctx, output, attr, expiry);
    if (new_ctx && (ctx || SUCCEEDED(status))) new_ctx->dwUpper = (ULONG_PTR)&tls_tag;
    return status;
}

/* Calls that schannel_wrapper implements */
#define ROUTE(name, table, params, args) \
SECURITY_STATUS WINAPI tls_##name params \
{ \
    if (is_tls_handle(handle)) return table->name args; \
    return name args; \
}

ROUTE(FreeCredentialsHandle, tls_tableW, (PCredHandle handle), (handle))
ROUTE(DeleteSecurityContext, tls_tableW, (PCtxtHandle handle), (handle))
ROUTE(ApplyControlToken, tls_tableW, (PCtxtHandle handle, PSecBufferDesc input), (handle, input))
ROUTE(QueryContextAttributesA, tls_tableA, (PCtxtHandle handle, ULONG attr, void *buffer), (handle, attr, buffer))
ROUTE(QueryContextAttributesW, tls_tableW, (PCtxtHandle handle, ULONG attr, void *buffer), (handle, attr, buffer))
ROUTE(QueryCredentialsAttributesA, tls_tableA, (PCredHandle handle, ULONG attr, void *buffer), (handle, attr, buffer))
ROUTE(QueryCredentialsAttributesW, tls_tableW, (PCredHandle handle, ULONG attr, void *buffer), (handle, attr, buffer))
ROUTE(EncryptMessage, tls_tableW, (PCtxtHandle handle, ULONG qop, PSecBufferDesc message, ULONG seq),
      (handle, qop, message, seq))
ROUTE(DecryptMessage, tls_tableW, (PCtxtHandle handle, PSecBufferDesc message, ULONG seq, PULONG qop),
      (handle, message, seq, qop))

/* Calls that make no sense for a TLS client, but must not reach the native
 * library, which would take dwUpper for a pointer to one of its packages */
#define REFUSE(name, params, args) \
SECURITY_STATUS WINAPI tls_##name params \
{ \
    if (is_tls_handle(handle)) return SEC_E_UNSUPPORTED_FUNCTION; \
    return name args; \
}

REFUSE(CompleteAuthToken, (PCtxtHandle handle, PSecBufferDesc token), (handle, token))
REFUSE(ImpersonateSecurityContext, (PCtxtHandle handle), (handle))
REFUSE(RevertSecurityContext, (PCtxtHandle handle), (handle))
REFUSE(MakeSignature, (PCtxtHandle handle, ULONG qop, PSecBufferDesc message, ULONG seq), (handle, qop, message, seq))
REFUSE(VerifySignature, (PCtxtHandle handle, PSecBufferDesc message, ULONG seq, PULONG qop),
       (handle, message, seq, qop))
REFUSE(ExportSecurityContext, (PCtxtHandle handle, ULONG flags, PSecBuffer package, void **token),
       (handle, flags, package, token))
REFUSE(QuerySecurityContextToken, (PCtxtHandle handle, HANDLE *token), (handle, token))
REFUSE(SetContextAttributesA, (PCtxtHandle handle, ULONG attr, void *buffer, ULONG size), (handle, attr, buffer, size))
REFUSE(SetContextAttributesW, (PCtxtHandle handle, ULONG attr, void *buffer, ULONG size), (handle, attr, buffer, size))
REFUSE(AddCredentialsA, (PCredHandle handle, LPSTR principal, LPSTR package, ULONG use, void *auth_data,
                         SEC_GET_KEY_FN get_key, void *get_key_arg, PTimeStamp expiry),
       (handle, principal, package, use, auth_data, get_key, get_key_arg, expiry))
REFUSE(AddCredentialsW, (PCredHandle handle, LPWSTR principal, LPWSTR package, ULONG use, void *auth_data,
                         SEC_GET_KEY_FN get_key, void *get_key_arg, PTimeStamp expiry),
       (handle, principal, package, use, auth_data, get_key, get_key_arg, expiry))

/* Applications may also call through the function table */
#define ROUTE_COMMON(table) \
    table.FreeCredentialsHandle = tls_FreeCredentialsHandle; \
    table.CompleteAuthToken = tls_CompleteAuthToken; \
    table.DeleteSecurityContext = tls_DeleteSecurityContext; \
    table.ApplyControlToken = tls_ApplyControlToken; \
    table.ImpersonateSecurityContext = tls_ImpersonateSecurityContext; \
    table.RevertSecurityContext = tls_RevertSecurityContext; \
    table.MakeSignature = tls_MakeSignature; \
    table.VerifySignature = tls_VerifySignature; \
    table.Reserved3 = tls_EncryptMessage; /* SealMessage and UnsealMessage */ \
    table.Reserved4 = tls_DecryptMessage; \
    table.ExportSecurityContext = tls_ExportSecurityContext; \
    table.QuerySecurityContextToken = tls_QuerySecurityContextToken; \
    table.EncryptMessage = tls_EncryptMessage; \
    table.DecryptMessage = tls_DecryptMessage

PSecurityFunctionTableA WINAPI tls_InitSecurityInterfaceA(void)
{
    static SecurityFunctionTableA table;
    SecurityFunctionTableA copy;
    PSecurityFunctionTableA native = InitSecurityInterfaceA();

    if (!native) return NULL;

    copy = *native;
    ROUTE_COMMON(copy);
    copy.AcquireCredentialsHandleA = tls_AcquireCredentialsHandleA;
    copy.InitializeSecurityContextA = tls_InitializeSecurityContextA;
    copy.QueryContextAttributesA = tls_QueryContextAttributesA;
    copy.QueryCredentialsAttributesA = tls_QueryCredentialsAttributesA;
    copy.AddCredentialsA = tls_AddCredentialsA;
    if (copy.dwVersion >= 2) copy.SetContextAttributesA = tls_SetContextAttributesA;

    /* Every caller writes the same values */
    table = copy;
    return &table;
}

PSecurityFunctionTableW WINAPI tls_InitSecurityInterfaceW(void)
{
    static SecurityFunctionTableW table;
    SecurityFunctionTableW copy;
    PSecurityFunctionTableW native = InitSecurityInterfaceW();

    if (!native) return NULL;

    copy = *native;
    ROUTE_COMMON(copy);
    copy.AcquireCredentialsHandleW = tls_AcquireCredentialsHandleW;
    copy.InitializeSecurityContextW = tls_InitializeSecurityContextW;
    copy.QueryContextAttributesW = tls_QueryContextAttributesW;
    copy.QueryCredentialsAttributesW = tls_QueryCredentialsAttributesW;
    copy.AddCredentialsW = tls_AddCredentialsW;
    if (copy.dwVersion >= 2) copy.SetContextAttributesW = tls_SetContextAttributesW;

    table = copy;
    return &table;
}
