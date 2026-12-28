@ stdcall AcceptSecurityContext(ptr ptr ptr long long ptr ptr ptr ptr)
@ stdcall AcquireCredentialsHandleA(str str long ptr ptr ptr ptr ptr ptr) tls_AcquireCredentialsHandleA
@ stdcall AcquireCredentialsHandleW(wstr wstr long ptr ptr ptr ptr ptr ptr) tls_AcquireCredentialsHandleW
@ stdcall AddCredentialsA(ptr str str long ptr ptr ptr ptr) tls_AddCredentialsA
@ stdcall AddCredentialsW(ptr wstr wstr long ptr ptr ptr ptr) tls_AddCredentialsW
@ stdcall AddSecurityPackageA(str ptr)
@ stdcall AddSecurityPackageW(wstr ptr)
;@ stdcall ApplyControlTokenA(ptr ptr)
@ stdcall ApplyControlToken(ptr ptr) tls_ApplyControlToken
@ stdcall CompleteAuthToken(ptr ptr) tls_CompleteAuthToken
@ stdcall CredMarshalTargetInfo(ptr ptr ptr)
@ stdcall CredUnmarshalTargetInfo(long long long long)
@ stdcall DecryptMessage(ptr ptr long ptr) tls_DecryptMessage
@ stdcall DeleteSecurityContext(ptr) tls_DeleteSecurityContext
@ stdcall DeleteSecurityPackageA(str)
@ stdcall DeleteSecurityPackageW(wstr)
@ stdcall EncryptMessage(ptr long ptr long) tls_EncryptMessage
@ stdcall EnumerateSecurityPackagesA(ptr ptr)
@ stdcall EnumerateSecurityPackagesW(ptr ptr)
@ stdcall ExportSecurityContext(ptr long ptr ptr) tls_ExportSecurityContext
@ stdcall FreeContextBuffer(ptr)
@ stdcall FreeCredentialsHandle(ptr) tls_FreeCredentialsHandle
@ stdcall GetComputerObjectNameA(long ptr ptr)
@ stdcall GetComputerObjectNameW(long ptr ptr)
@ stdcall GetSecurityUserInfo(ptr long ptr)
@ stdcall GetUserNameExA(long ptr ptr)
@ stdcall GetUserNameExW(long ptr ptr)
@ stdcall ImpersonateSecurityContext(ptr) tls_ImpersonateSecurityContext
@ stdcall ImportSecurityContextA(str ptr ptr ptr)
@ stdcall ImportSecurityContextW(wstr ptr ptr ptr)
@ stdcall InitSecurityInterfaceA() tls_InitSecurityInterfaceA
@ stdcall InitSecurityInterfaceW() tls_InitSecurityInterfaceW
@ stdcall InitializeSecurityContextA(ptr ptr str long long long ptr long ptr ptr ptr ptr) tls_InitializeSecurityContextA
@ stdcall InitializeSecurityContextW(ptr ptr wstr long long long ptr long ptr ptr ptr ptr) tls_InitializeSecurityContextW
@ stdcall LsaCallAuthenticationPackage(long long ptr long ptr ptr ptr)
@ stdcall LsaConnectUntrusted(long)
@ stdcall LsaDeregisterLogonProcess(long)
@ stdcall LsaEnumerateLogonSessions(ptr ptr)
@ stdcall LsaFreeReturnBuffer(ptr)
@ stdcall LsaGetLogonSessionData(ptr ptr)
@ stdcall LsaLogonUser(ptr ptr long long ptr long ptr ptr ptr ptr ptr ptr ptr ptr)
@ stdcall LsaLookupAuthenticationPackage(ptr ptr ptr)
@ stdcall LsaRegisterLogonProcess(ptr ptr ptr)
@ stdcall LsaRegisterPolicyChangeNotification(long ptr)
@ stdcall LsaUnregisterPolicyChangeNotification(long ptr)
@ stdcall MakeSignature(ptr long ptr long) tls_MakeSignature
@ stdcall QueryContextAttributesA(ptr long ptr) tls_QueryContextAttributesA
@ stdcall QueryContextAttributesW(ptr long ptr) tls_QueryContextAttributesW
@ stdcall QueryCredentialsAttributesA(ptr long ptr) tls_QueryCredentialsAttributesA
@ stdcall QueryCredentialsAttributesW(ptr long ptr) tls_QueryCredentialsAttributesW
@ stdcall QuerySecurityContextToken(ptr ptr) tls_QuerySecurityContextToken
@ stdcall QuerySecurityPackageInfoA(str ptr)
@ stdcall QuerySecurityPackageInfoW(wstr ptr)
@ stdcall RevertSecurityContext(ptr) tls_RevertSecurityContext
@ stdcall SaslAcceptSecurityContext(ptr ptr ptr long long ptr ptr long ptr)
@ stdcall SaslEnumerateProfilesA(str ptr)
@ stdcall SaslEnumerateProfilesW(wstr ptr)
@ stdcall SaslGetContextOption(ptr long ptr long ptr) securbase.SaslGetContextOption
@ stdcall SaslGetProfilePackageA(str ptr)
@ stdcall SaslGetProfilePackageW(wstr ptr)
@ stdcall SaslIdentifyPackageA(ptr ptr)
@ stdcall SaslIdentifyPackageW(ptr ptr)
@ stdcall SaslInitializeSecurityContextA(ptr ptr str long long long ptr long ptr ptr long ptr)
@ stdcall SaslInitializeSecurityContextW(ptr ptr wstr long long long ptr long ptr ptr long ptr)
@ stdcall SaslSetContextOption(ptr long ptr long long) securbase.SaslSetContextOption
@ stdcall SealMessage(ptr long ptr long) tls_EncryptMessage
@ stdcall SecCacheSspiPackages()
@ stdcall SecDeleteUserModeContext(ptr)
@ stdcall SecInitUserModeContext(ptr ptr)
@ stdcall SecpFreeMemory(ptr)
@ stdcall SecpSetIPAddress(ptr long) ;securnew.SecpSetIPAddress
@ stdcall SecpTranslateName(ptr wstr long long long long)
@ stdcall SecpTranslateNameEx(ptr wstr long long long long)
@ stdcall SetContextAttributesA(ptr long ptr long) tls_SetContextAttributesA
@ stdcall SetContextAttributesW(ptr long ptr long) tls_SetContextAttributesW
@ stdcall SetCredentialsAttributesA(ptr long ptr long) securbase.SetCredentialsAttributesA
@ stdcall SetCredentialsAttributesW(ptr long ptr long) securbase.SetCredentialsAttributesW
@ stdcall TranslateNameA(str long long ptr ptr)
@ stdcall TranslateNameW(wstr long long ptr ptr)
@ stdcall UnsealMessage(ptr ptr long ptr) tls_DecryptMessage
@ stdcall VerifySignature(ptr ptr long ptr) tls_VerifySignature

#from Vista
@ stdcall ChangeAccountPasswordA(wstr wstr wstr wstr wstr long long ptr) sspicli.ChangeAccountPasswordA
@ stdcall ChangeAccountPasswordW(wstr wstr wstr wstr wstr long long ptr) sspicli.ChangeAccountPasswordW
#@ stdcall CloseLsaPerformanceData()
#@ stdcall CollectLsaPerformanceData(wstr ptr ptr ptr)
@ stdcall CredParseUserNameWithType(wstr ptr ptr long)
#@ stdcall OpenLsaPerformanceData(ptr)
@ stdcall SeciAllocateAndSetCallFlags(ptr long) sspicli.SeciAllocateAndSetCallFlags
@ stdcall SeciAllocateAndSetIPAddress(ptr long long) sspicli.SeciAllocateAndSetIPAddress
@ stdcall SeciFreeCallContext() sspicli.SeciFreeCallContext
@ stdcall SecpSetCallFlags(long)
@ stdcall SspiEncodeAuthIdentityAsStrings(ptr ptr ptr ptr) sspicli.SspiEncodeAuthIdentityAsStrings
@ stdcall SspiEncodeStringsAsAuthIdentity(wstr wstr wstr ptr) sspicli.SspiEncodeStringsAsAuthIdentity
@ stdcall SspiFreeAuthIdentity(ptr) sspicli.SspiFreeAuthIdentity
@ stdcall SspiLocalFree(ptr) sspicli.SspiLocalFree
@ stdcall SspiPrepareForCredWrite(ptr wstr ptr ptr ptr ptr ptr) sspicli.SspiPrepareForCredWrite
@ stdcall SspiZeroAuthIdentity(ptr) sspicli.SspiZeroAuthIdentity

#Only on XP x64
@ stdcall -arch=x86_64 SupportsChannelBinding() securbase.SupportsChannelBinding

#sspicli functions
@ stdcall SspiCompareAuthIdentities(ptr ptr ptr ptr) sspicli.SspiCompareAuthIdentities
@ stdcall SspiCopyAuthIdentity(ptr ptr) sspicli.SspiCopyAuthIdentity
@ stdcall SspiMarshalAuthIdentity(ptr ptr ptr) sspicli.SspiMarshalAuthIdentity
@ stdcall SspiUnmarshalAuthIdentity(long str ptr) sspicli.SspiUnmarshalAuthIdentity