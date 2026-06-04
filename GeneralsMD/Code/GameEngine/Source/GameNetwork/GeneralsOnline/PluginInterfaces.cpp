#include "GameNetwork/GeneralsOnline/PluginInterfaces.h"
#include "../NGMP_include.h"
#include "../NetworkMesh.h"
#include "../OnlineServices_Init.h"
#include "../OnlineServices_Auth.h"
#include <mutex>

#define AC_PLUGIN_LOAD_FUNCTION(funcName) \
    AnticheatPlugInterface::Functions.fn##funcName = (FuncDef##funcName)GetProcAddress(g_hACPluginModule, #funcName); \
    if (!AnticheatPlugInterface::Functions.fn##funcName) \
    { \
        NetworkLog(ELogVerbosity::LOG_RELEASE, "Failed to find " #funcName " function"); \
        AnticheatPlugInterface::ClearHostCallbacks(); \
        FreeLibrary(g_hACPluginModule); \
        g_hACPluginModule = nullptr; \
        AnticheatPlugInterface::Functions = AnticheatPlugInterface::AnticheatPluginFunctionPtrs(); \
        return; \
    }

static std::recursive_mutex g_ACHostStateMutex;

static DWORD GetHostCallbackThreadId()
{
    return GetCurrentThreadId();
}

bool AnticheatPlugInterface::IsExternalProcessRunning()
{
    if (IsPluginLoaded() && Functions.fnIsExternalProcessRunning != nullptr)
    {
        return Functions.fnIsExternalProcessRunning();
    }

    return false;
}

int AnticheatPlugInterface::GetAnticheatIdentifier()
{
    if (IsPluginLoaded() && Functions.fnGetAnticheatIdentifier != nullptr)
    {
        return Functions.fnGetAnticheatIdentifier();
    }

    return 0;
}

int AnticheatPlugInterface::GetConnectionLatencyForUser(std::string mwUserID, uint32_t goUserID)
{
    if (IsPluginLoaded() && Functions.fnGetConnectionLatencyForUser != nullptr)
    {
        return Functions.fnGetConnectionLatencyForUser(mwUserID.c_str(), goUserID);
    }

    return 0;
}

void AnticheatPlugInterface::LoadPlugin(const char* szPluginName)
{
    std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

    if (g_hACPluginModule != nullptr || IsPluginLoaded())
    {
        return;
    }

    if (szPluginName == nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: Plugin name is null");
        m_bPluginLoadFailed = true;
        return;
    }

    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Attempting to load plugin from %s", szPluginName);

#if defined(_DEBUG)
    szPluginName = "F:\\gen\\ACPlugin_EAC\\build\\Debug\\easyanticheat.dll";
#endif

    m_bPluginLoadFailed = false;
    g_hACPluginModule = LoadLibraryA(szPluginName);

    if (!g_hACPluginModule)
    {
        g_hACPluginModule = nullptr;
        m_bPluginLoadFailed = true;

        DWORD err = GetLastError();
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Failed to load %s (%u)", szPluginName, err);
    }
    else
    {
        m_bShuttingDown = false;
        m_bSessionActive = false;
        m_bLoginInFlight = false;
        m_bEventsHooked = false;
        ++m_callbackGeneration;
        ++m_loginCallbackGeneration;
        Functions = AnticheatPluginFunctionPtrs();

        // set logger 
        AC_PLUGIN_LOAD_FUNCTION(SetLoggingFunction);
        Functions.fnClearHostCallbacks = (FuncDefClearHostCallbacks)GetProcAddress(g_hACPluginModule, "ClearHostCallbacks");

        Functions.fnSetLoggingFunction([](const char* szMsg)
            {
                //MessageBoxA(nullptr, szMsg, szMsg, MB_OK);
                NetworkLog(ELogVerbosity::LOG_RELEASE, "%s", szMsg != nullptr ? szMsg : "(null)");
            });

        // Initialize AC
        AC_PLUGIN_LOAD_FUNCTION(Initialize);

        int result = Functions.fnInitialize([](const char* szMiddlewareID, uint64_t goUserID, EConnectionState newState) // on connection state changed callback
            {
                const uint64_t generation = AnticheatPlugInterface::m_callbackGeneration;
                NetworkLog(ELogVerbosity::LOG_RELEASE,
                    "[AC] ConnectionState callback thread=%lu generation=%llu peer=%" PRIu64 " shuttingDown=%d state=%d",
                    GetHostCallbackThreadId(),
                    (unsigned long long)generation,
                    goUserID,
                    AnticheatPlugInterface::m_bShuttingDown ? 1 : 0,
                    (int)newState);

                if (AnticheatPlugInterface::m_bShuttingDown || !AnticheatPlugInterface::m_bEventsHooked)
                {
                    return;
                }

                NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
                if (pMesh != nullptr)
                {
                    std::map<int64_t, PlayerConnection>& connections = pMesh->GetAllConnections();
                    for (auto& kvPair : connections)
                    {
                        if (kvPair.first == goUserID)
                        {
                            kvPair.second.UpdateState(newState, pMesh);
                        }
                    }
                }
            });
        NetworkLog(ELogVerbosity::LOG_RELEASE, "Initialize result = %d", result);

        // check loaded
        AC_PLUGIN_LOAD_FUNCTION(IsExternalProcessRunning);

        AC_PLUGIN_LOAD_FUNCTION(GetAnticheatIdentifier);

#if _DEBUG
        if (ApplicationHWnd != nullptr)
        {
            SetWindowText(ApplicationHWnd, Functions.fnIsExternalProcessRunning() ? "SECURED" : "INSECURE");
        }
#endif

        // integrity callback
        AC_PLUGIN_LOAD_FUNCTION(SetACIntegrityViolationOccurredCallback);

        Functions.fnSetACIntegrityViolationOccurredCallback([](const char* szReason, int violationType)
            {
                if (szReason == nullptr)
                {
                    szReason = "(null reason)";
                }

                NetworkLog(ELogVerbosity::LOG_RELEASE,
                    "[AC] Integrity callback thread=%lu generation=%llu shuttingDown=%d violation=%d",
                    GetHostCallbackThreadId(),
                    (unsigned long long)AnticheatPlugInterface::m_callbackGeneration,
                    AnticheatPlugInterface::m_bShuttingDown ? 1 : 0,
                    violationType);

                if (AnticheatPlugInterface::m_bShuttingDown || !AnticheatPlugInterface::m_bEventsHooked)
                {
                    return;
                }

                NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Leaving lobby, local AC integrity violation occured (%d): %s.", violationType, szReason);
                g_bPendingExitLobby = true;
            });

        // set action required callback
        AC_PLUGIN_LOAD_FUNCTION(SetACActionRequiredCallback);

        Functions.fnSetACActionRequiredCallback([](uint32_t userID, const char* szReason, EAnticheatActionType actionType, EAnticheatActionReason actionReason)
            {
                if (szReason == nullptr)
                {
                    szReason = "(null reason)";
                }

                NetworkLog(ELogVerbosity::LOG_RELEASE,
                    "[AC] Action callback thread=%lu generation=%llu peer=%u shuttingDown=%d",
                    GetHostCallbackThreadId(),
                    (unsigned long long)AnticheatPlugInterface::m_callbackGeneration,
                    userID,
                    AnticheatPlugInterface::m_bShuttingDown ? 1 : 0);

                if (AnticheatPlugInterface::m_bShuttingDown || !AnticheatPlugInterface::m_bEventsHooked)
                {
                    return;
                }

                NGMP_OnlineServices_AuthInterface* pAuthInterface = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_AuthInterface>();

                NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Action required: %s", szReason);

                if (pAuthInterface == nullptr)
                {
                    // no auth interface? bail out
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Leaving lobby, lobby isn't secure, no auth interface.");
                    g_bPendingExitLobby = true;
                    return;
                }

                // If it's us, leave, if its someone else, d/c them
                uint32_t localUserID = pAuthInterface->GetUserID();
                if (localUserID == userID)
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Leaving lobby, lobby isn't secure, action was requested against local user.");
                    g_bPendingExitLobby = true;
                }
                else
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Disconnecting remote user, lobby isn't secure, action was requested against remote user %u.", userID);

                    NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
                    if (pMesh != nullptr)
                    {
                        pMesh->DisconnectUser(userID);
                        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Disconnected: %u.", userID);
                    }
                    else // no mesh, just back out
                    {
                        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Leaving lobby, lobby isn't secure, actionable player was remote, but no mesh exists to take action.");
                        g_bPendingExitLobby = true;
                    }
                }
            });

        // set transport callback
        AC_PLUGIN_LOAD_FUNCTION(SetSendMessageViaTransportCallback);
        Functions.fnSetSendMessageViaTransportCallback([](uint32_t goUserID, const void* pData, uint32_t dataLen)
            {
                NetworkLog(ELogVerbosity::LOG_RELEASE,
                    "[AC] Transport callback thread=%lu generation=%llu peer=%u shuttingDown=%d bytes=%u",
                    GetHostCallbackThreadId(),
                    (unsigned long long)AnticheatPlugInterface::m_callbackGeneration,
                    goUserID,
                    AnticheatPlugInterface::m_bShuttingDown ? 1 : 0,
                    dataLen);

                if (AnticheatPlugInterface::m_bShuttingDown || !AnticheatPlugInterface::m_bEventsHooked)
                {
                    return;
                }

                if (pData == nullptr || dataLen == 0)
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: SendMessageViaTransport received null/empty data");
                    return;
                }

                // prefer websocket if we have it, otherwise fall back to p2p mesh
                bool bFallbackToP2P = false;

                if (AnticheatPlugInterface::DoesACPluginProvideSecureGameTransport())
                {
                    bFallbackToP2P = true;
                }
                else
                {
                    std::shared_ptr<WebSocket>  pWS = NGMP_OnlineServicesManager::GetWebSocket();
                    if (pWS != nullptr)
                    {
                        if (pWS->IsConnected())
                        {
                            if (dataLen > 0)
                            {
                                std::vector<uint8_t> vecPayload((uint8_t*)pData, (uint8_t*)pData + dataLen);
                                pWS->SendData_ACMessage(goUserID, vecPayload);
                            }
                            else
                            {
                                bFallbackToP2P = true;
                            }
                        }
                        else
                        {
                            bFallbackToP2P = true;
                        }
                    }
                    else
                    {
                        bFallbackToP2P = true;
                    }
                }

                if (bFallbackToP2P)
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] AC Packets - WebSocket unavailable, falling back to P2P");
                    NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
                    if (pMesh != nullptr)
                    {
                        pMesh->SendACPacket(goUserID, pData, dataLen);
                    }
                    else
                    {
                        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: Cannot send AC packet - NetworkMesh is null");
                    }
                }
            });

        // AC network message arrived callback
        AC_PLUGIN_LOAD_FUNCTION(ACMessageArrivedViaTransport);

        // transport funcs
        AC_PLUGIN_LOAD_FUNCTION(DoesACPluginProvideSecureGameTransport);
        AC_PLUGIN_LOAD_FUNCTION(StartSignalling);
        AC_PLUGIN_LOAD_FUNCTION(SendPacket);
        AC_PLUGIN_LOAD_FUNCTION(GetNextRecvPacketSize);
        AC_PLUGIN_LOAD_FUNCTION(RecvPacket);
        AC_PLUGIN_LOAD_FUNCTION(GetConnectionLatencyForUser);

        AC_PLUGIN_LOAD_FUNCTION(DisconnectPlayer);
        AC_PLUGIN_LOAD_FUNCTION(DisconnectAll);

        // Login funcs
        AC_PLUGIN_LOAD_FUNCTION(Login);
        AC_PLUGIN_LOAD_FUNCTION(RefreshToken);
        AC_PLUGIN_LOAD_FUNCTION(IsLoggedIn);
        AC_PLUGIN_LOAD_FUNCTION(GetMiddlewareAuthToken);

        // Begin and end session funcs
        AC_PLUGIN_LOAD_FUNCTION(BeginSession);
        AC_PLUGIN_LOAD_FUNCTION(EndSession);

        // register player funcs
        AC_PLUGIN_LOAD_FUNCTION(RegisterPlayer);
        AC_PLUGIN_LOAD_FUNCTION(DeregisterPlayer);

        AC_PLUGIN_LOAD_FUNCTION(Tick);
        AC_PLUGIN_LOAD_FUNCTION(Shutdown);
    }
}

bool AnticheatPlugInterface::g_bPendingExitLobby = false;

void AnticheatPlugInterface::AC_NetworkMessageArrived(uint32_t goUserID, void* pData, uint32_t dataLen)
{
    FuncDefACMessageArrivedViaTransport messageArrivedFn = nullptr;

    if (pData == nullptr || dataLen == 0)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: AC_NetworkMessageArrived received null/empty data");
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown || !m_bSessionActive)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] Dropping AC network message generation=%llu peer=%u shuttingDown=%d active=%d",
                (unsigned long long)m_callbackGeneration,
                goUserID,
                m_bShuttingDown ? 1 : 0,
                m_bSessionActive ? 1 : 0);
            return;
        }

        if (IsPluginLoaded())
        {
            messageArrivedFn = Functions.fnACMessageArrivedViaTransport;
        }
    }

    if (messageArrivedFn != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] fnOnMessageArrivedViaTransport");
        messageArrivedFn(goUserID, pData, dataLen);
    }
}


void AnticheatPlugInterface::Authenticate()
{
    FuncDefLogin loginFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown || m_bLoginInFlight)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] Authenticate ignored generation=%llu loginInFlight=%d shuttingDown=%d",
                (unsigned long long)m_callbackGeneration,
                m_bLoginInFlight ? 1 : 0,
                m_bShuttingDown ? 1 : 0);
            return;
        }

        if (!IsPluginLoaded() || Functions.fnLogin == nullptr)
        {
            return;
        }

        loginFn = Functions.fnLogin;
    }

    NGMP_OnlineServices_AuthInterface* pAuthInterface = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_AuthInterface>();
    if (pAuthInterface == nullptr)
    {
        return;
    }

    std::string authToken = pAuthInterface->GetAuthToken();

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        if (m_bShuttingDown || m_bLoginInFlight)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] Authenticate ignored after auth lookup generation=%llu loginInFlight=%d shuttingDown=%d",
                (unsigned long long)m_callbackGeneration,
                m_bLoginInFlight ? 1 : 0,
                m_bShuttingDown ? 1 : 0);
            return;
        }

        ++m_loginCallbackGeneration;
        m_bLoginInFlight = true;
    }

    loginFn(authToken.c_str(),
        [](bool bSuccess)
        {
            FuncDefIsLoggedIn isLoggedInFn = nullptr;
            FuncDefGetMiddlewareAuthToken getMiddlewareAuthTokenFn = nullptr;

            {
                std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

                if (AnticheatPlugInterface::m_bShuttingDown || !AnticheatPlugInterface::m_bLoginInFlight)
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE,
                        "[AC] Login callback ignored generation=%llu shuttingDown=%d loginInFlight=%d",
                        (unsigned long long)AnticheatPlugInterface::m_loginCallbackGeneration,
                        AnticheatPlugInterface::m_bShuttingDown ? 1 : 0,
                        AnticheatPlugInterface::m_bLoginInFlight ? 1 : 0);
                    return;
                }

                AnticheatPlugInterface::m_bLoginInFlight = false;

                if (!bSuccess)
                {
                    // TODO_AC: Handle this, its a fatal error
                    return;
                }

                m_tokenCreationTime = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::utc_clock::now().time_since_epoch()).count();
                isLoggedInFn = Functions.fnIsLoggedIn;
                getMiddlewareAuthTokenFn = Functions.fnGetMiddlewareAuthToken;
            }

            if (isLoggedInFn != nullptr && isLoggedInFn())
            {
                char buf[4196];
                if (getMiddlewareAuthTokenFn != nullptr && getMiddlewareAuthTokenFn(buf, sizeof(buf)))
                {
                    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Got MW token: %s", buf);

                    // Now we can begin login
                    NGMP_OnlineServices_AuthInterface* pAuthInterface = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_AuthInterface>();
                    if (pAuthInterface != nullptr)
                    {
                        pAuthInterface->SendMiddlewareToken(std::string(buf));
                    }
                    else
                    {
                        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: Auth interface became null during login callback");
                    }
                }
            }
            else
            {
                // TODO_AC: Handle this, its a fatal error
            }
        });
}

bool g_bSessionStarted = false;

void AnticheatPlugInterface::BeginSession()
{
    FuncDefIsLoggedIn isLoggedInFn = nullptr;
    FuncDefBeginSession beginSessionFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] BeginSession() called");
        NetworkLog(ELogVerbosity::LOG_RELEASE,
            "[AC] IsPluginLoaded=%d, fnBeginSession=%p generation=%llu active=%d shuttingDown=%d",
            IsPluginLoaded(),
            Functions.fnBeginSession,
            (unsigned long long)m_callbackGeneration,
            m_bSessionActive ? 1 : 0,
            m_bShuttingDown ? 1 : 0);

        if (m_bShuttingDown)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] BeginSession ignored during shutdown");
            return;
        }

        if (m_bSessionActive)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] BeginSession ignored; host session already active");
            return;
        }

        if (!IsPluginLoaded() || Functions.fnBeginSession == nullptr)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: Cannot call fnBeginSession - plugin not loaded or function pointer is null");
            return;
        }

        isLoggedInFn = Functions.fnIsLoggedIn;
        beginSessionFn = Functions.fnBeginSession;
    }

    if (isLoggedInFn != nullptr && !isLoggedInFn())
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] BeginSession ignored; plugin is not logged in yet");
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        if (m_bShuttingDown || m_bSessionActive)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] BeginSession ignored after login check generation=%llu active=%d shuttingDown=%d",
                (unsigned long long)m_callbackGeneration,
                m_bSessionActive ? 1 : 0,
                m_bShuttingDown ? 1 : 0);
            return;
        }

        ++m_callbackGeneration;
        m_bSessionActive = true;
        m_bEventsHooked = false;
    }

    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Calling plugin fnBeginSession()");
    beginSessionFn();

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        if (m_bShuttingDown)
        {
            m_bSessionActive = false;
            g_bSessionStarted = false;
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Plugin fnBeginSession() completed during shutdown");
            return;
        }

        g_bSessionStarted = true;
        m_bEventsHooked = true;
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Plugin fnBeginSession() completed");
    }
}

void AnticheatPlugInterface::EndSession()
{
    FuncDefEndSession endSessionFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        NetworkLog(ELogVerbosity::LOG_RELEASE,
            "[AC] EndSession() called generation=%llu active=%d shuttingDown=%d",
            (unsigned long long)m_callbackGeneration,
            m_bSessionActive ? 1 : 0,
            m_bShuttingDown ? 1 : 0);

        if (!m_bSessionActive)
        {
            ++m_callbackGeneration;
            m_bEventsHooked = false;
            g_bSessionStarted = false;
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] EndSession ignored; host session is not active");
            return;
        }

        ++m_callbackGeneration;
        m_bEventsHooked = false;
        g_bSessionStarted = false;
        m_bSessionActive = false;

        if (IsPluginLoaded())
        {
            endSessionFn = Functions.fnEndSession;
        }
    }

    if (endSessionFn != nullptr)
    {
        endSessionFn();
    }
}

bool AnticheatPlugInterface::DoesACPluginProvideSecureGameTransport()
{
    if (IsPluginLoaded() && Functions.fnDoesACPluginProvideSecureGameTransport != nullptr)
    {
        return Functions.fnDoesACPluginProvideSecureGameTransport();
    }

    return false;
}

void AnticheatPlugInterface::SendPacket(const char* szMiddlewareUserID, uint64_t targetGoUserID, void* pData, int numBytes, ENetworkChannels channel, EPacketReliability reliability)
{
    if (IsPluginLoaded() && Functions.fnSendPacket != nullptr)
    {
        Functions.fnSendPacket(szMiddlewareUserID, targetGoUserID, pData, numBytes, channel, reliability);
    }
}

void AnticheatPlugInterface::StartSignalling(const char* szMiddlewareUserID, uint64_t goUserID)
{
    if (IsPluginLoaded() && Functions.fnStartSignalling != nullptr)
    {
        Functions.fnStartSignalling(szMiddlewareUserID, goUserID);
    }
}

int AnticheatPlugInterface::GetNextRecvPacketSize(uint8_t channelToReceiveOn)
{
    if (IsPluginLoaded() && Functions.fnGetNextRecvPacketSize != nullptr)
    {
        return Functions.fnGetNextRecvPacketSize(channelToReceiveOn);
    }

    return 0;
}

bool AnticheatPlugInterface::RecvPacket(uint8_t** pOutData, uint8_t channelToReceiveOn)
{
    if (IsPluginLoaded() && Functions.fnRecvPacket != nullptr)
    {
        return Functions.fnRecvPacket(pOutData, channelToReceiveOn);
    }

    return false;
}

void AnticheatPlugInterface::DisconnectPlayer(const char* szMiddlewareUserID, uint64_t goUserID)
{
    if (IsPluginLoaded() && Functions.fnDisconnectPlayer != nullptr)
    {
        return Functions.fnDisconnectPlayer(szMiddlewareUserID, goUserID);
    }
}

void AnticheatPlugInterface::DisconnectAll()
{
    if (IsPluginLoaded() && Functions.fnDisconnectAll != nullptr)
    {
        return Functions.fnDisconnectAll();
    }
}

AnticheatPlugInterface::AnticheatPluginFunctionPtrs AnticheatPlugInterface::Functions;

HMODULE AnticheatPlugInterface::g_hACPluginModule = nullptr;
bool AnticheatPlugInterface::m_bPluginLoadFailed = false;

int64_t AnticheatPlugInterface::m_tokenCreationTime = -1;
bool AnticheatPlugInterface::m_bSessionActive = false;
bool AnticheatPlugInterface::m_bLoginInFlight = false;
bool AnticheatPlugInterface::m_bEventsHooked = false;
bool AnticheatPlugInterface::m_bShuttingDown = false;
uint64_t AnticheatPlugInterface::m_callbackGeneration = 0;
uint64_t AnticheatPlugInterface::m_loginCallbackGeneration = 0;

bool AnticheatPlugInterface::RegisterPlayer(std::string mwUserID, uint32_t goUserID)
{
    bool shouldBeginSession = false;
    FuncDefRegisterPlayer registerPlayerFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] RegisterPlayer ignored during shutdown generation=%llu peer=%u",
                (unsigned long long)m_callbackGeneration,
                goUserID);
            return false;
        }

        shouldBeginSession = !g_bSessionStarted;
    }

    if (shouldBeginSession) // TODO_AC: This is hacky, it's because on lobby join, the server can send AC_REGISTER_PLAYER before we join the lobby, so we didnt actually start the session yet. We should buffer these messages until session start or something instead of relying on this hacky global
    {
        AnticheatPlugInterface::BeginSession();
    }

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown || !m_bSessionActive)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] RegisterPlayer ignored generation=%llu peer=%u shuttingDown=%d active=%d",
                (unsigned long long)m_callbackGeneration,
                goUserID,
                m_bShuttingDown ? 1 : 0,
                m_bSessionActive ? 1 : 0);
            return false;
        }

        if (IsPluginLoaded())
        {
            registerPlayerFn = Functions.fnRegisterPlayer;
        }
    }

    if (registerPlayerFn != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "RegisterPlayer: %s to %" PRIu32, mwUserID.c_str(), goUserID);

        bool bReg = registerPlayerFn(mwUserID.c_str(), goUserID);
        NetworkLog(ELogVerbosity::LOG_RELEASE, "RegisterPlayerFunc result: %d", bReg);
        return bReg;
    }

    return false;
}


bool AnticheatPlugInterface::DeregisterPlayer(std::string mwUserID, uint32_t goUserID)
{
    FuncDefDeregisterPlayer deregisterPlayerFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown || !m_bSessionActive)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] DeregisterPlayer ignored generation=%llu peer=%u shuttingDown=%d active=%d",
                (unsigned long long)m_callbackGeneration,
                goUserID,
                m_bShuttingDown ? 1 : 0,
                m_bSessionActive ? 1 : 0);
            return false;
        }

        if (IsPluginLoaded())
        {
            deregisterPlayerFn = Functions.fnDeregisterPlayer;
        }
    }

    if (deregisterPlayerFn != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "DeregisterPlayer: %s to %" PRIu32, mwUserID.c_str(), goUserID);

        bool bReg = deregisterPlayerFn(mwUserID.c_str(), goUserID);
        NetworkLog(ELogVerbosity::LOG_RELEASE, "DeregisterPlayerFunc result: %d", bReg);
        return bReg;
    }

    return false;
}

void AnticheatPlugInterface::Tick()
{
    FuncDefTick tickFn = nullptr;
    FuncDefIsLoggedIn isLoggedInFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown)
        {
            return;
        }

        if (IsPluginLoaded())
        {
            tickFn = Functions.fnTick;
            isLoggedInFn = Functions.fnIsLoggedIn;
        }
    }

    if (tickFn != nullptr)
    {
        tickFn();
    }

    // Do we need to refresh our token?
    if (isLoggedInFn != nullptr && isLoggedInFn())
    {
        int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::utc_clock::now().time_since_epoch()).count();
        if (m_tokenCreationTime != -1 && now - m_tokenCreationTime >= 45 * 60 * 1000) // refresh every 45m, tokens last 60m, giving us a 15m buffer to refresh and retry if something goes wrong
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Token is about to expire, refreshing...");
            RefreshToken();
        }
    }
}

void AnticheatPlugInterface::RefreshToken()
{
    FuncDefRefreshToken refreshTokenFn = nullptr;
    FuncDefIsLoggedIn isLoggedInFn = nullptr;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (m_bShuttingDown || m_bLoginInFlight)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] RefreshToken ignored generation=%llu loginInFlight=%d shuttingDown=%d",
                (unsigned long long)m_callbackGeneration,
                m_bLoginInFlight ? 1 : 0,
                m_bShuttingDown ? 1 : 0);
            return;
        }

        if (!IsPluginLoaded() || Functions.fnRefreshToken == nullptr || Functions.fnIsLoggedIn == nullptr)
        {
            return;
        }

        refreshTokenFn = Functions.fnRefreshToken;
        isLoggedInFn = Functions.fnIsLoggedIn;
    }

    if (isLoggedInFn == nullptr || !isLoggedInFn())
    {
        return;
    }

    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Refreshing token");
    NGMP_OnlineServices_AuthInterface* pAuthInterface = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_AuthInterface>();
    if (pAuthInterface == nullptr)
    {
        return;
    }

    std::string authToken = pAuthInterface->GetAuthToken();

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        if (m_bShuttingDown || m_bLoginInFlight)
        {
            NetworkLog(ELogVerbosity::LOG_RELEASE,
                "[AC] RefreshToken ignored after auth lookup generation=%llu loginInFlight=%d shuttingDown=%d",
                (unsigned long long)m_callbackGeneration,
                m_bLoginInFlight ? 1 : 0,
                m_bShuttingDown ? 1 : 0);
            return;
        }

        m_tokenCreationTime = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::utc_clock::now().time_since_epoch()).count();
        ++m_loginCallbackGeneration;
        m_bLoginInFlight = true;
    }

    refreshTokenFn(authToken.c_str(),
        [](bool bSuccess)
        {
            std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
            AnticheatPlugInterface::m_bLoginInFlight = false;
            NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Refreshed token: %d", bSuccess);
            if (!bSuccess)
            {
                NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] ERROR: Token refresh failed");
                // TODO_AC: Handle this, its a fatal error
                return;
            }
        });
}

void AnticheatPlugInterface::ClearHostCallbacks()
{
    FuncDefClearHostCallbacks clearHostCallbacksFn = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        clearHostCallbacksFn = Functions.fnClearHostCallbacks;
    }

    if (clearHostCallbacksFn != nullptr)
    {
        clearHostCallbacksFn();
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Cleared plugin host callbacks");
    }
}

void AnticheatPlugInterface::UnloadPlugin()
{
    HMODULE moduleToUnload = nullptr;
    FuncDefClearHostCallbacks clearHostCallbacksFn = nullptr;
    FuncDefEndSession endSessionFn = nullptr;
    FuncDefShutdown shutdownFn = nullptr;
    bool hadActiveSession = false;

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);

        if (!IsPluginLoaded())
        {
            return;
        }

        NetworkLog(ELogVerbosity::LOG_RELEASE,
            "[AC] Starting Shutdown generation=%llu active=%d loginInFlight=%d eventsHooked=%d",
            (unsigned long long)m_callbackGeneration,
            m_bSessionActive ? 1 : 0,
            m_bLoginInFlight ? 1 : 0,
            m_bEventsHooked ? 1 : 0);

        moduleToUnload = g_hACPluginModule;
        clearHostCallbacksFn = Functions.fnClearHostCallbacks;
        endSessionFn = Functions.fnEndSession;
        shutdownFn = Functions.fnShutdown;
        hadActiveSession = m_bSessionActive;

        m_bShuttingDown = true;
        ++m_callbackGeneration;
        ++m_loginCallbackGeneration;
        m_bEventsHooked = false;
        m_bLoginInFlight = false;
        m_bSessionActive = false;
        g_bSessionStarted = false;
    }

    if (clearHostCallbacksFn != nullptr)
    {
        clearHostCallbacksFn();
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Cleared plugin host callbacks");
    }

    if (hadActiveSession && endSessionFn != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Ending active session before plugin shutdown");
        endSessionFn();
    }

    if (shutdownFn != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Shutdown in progress");
        shutdownFn();
    }
    NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Shutdown Complete");

    if (moduleToUnload != nullptr)
    {
        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Unloading plugin");
        FreeLibrary(moduleToUnload);
    }

    {
        std::lock_guard<std::recursive_mutex> lock(g_ACHostStateMutex);
        if (g_hACPluginModule == moduleToUnload)
        {
            g_hACPluginModule = nullptr;
            Functions = AnticheatPluginFunctionPtrs();
            m_bPluginLoadFailed = false;
        }

        NetworkLog(ELogVerbosity::LOG_RELEASE, "[AC] Unloaded plugin");
    }
}
