#include <mod/amlmod.h>
#include <mod/logger.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

// Include only what is needed (more headers = slower mod loading)
#include <aml-psdk/game_sa/Events.h>
#include <aml-psdk/game_sa/entity/PlayerPed.h>
#include <aml-psdk/game_sa/entity/Ped.h>
#include <aml-psdk/game_sa/other/Population.h>
#include <aml-psdk/game_sa/engine/Streaming.h>
#include <aml-psdk/game_sa/ai/TaskManager.h>
#include <aml-psdk/game_sa/ai/PedIntelligence.h>
#include <aml-psdk/game_sa/ai/tasks/TaskTypes.h>

#include "protocol.h"

MYMOD(net.example.gtasa.lanmp, GTASA LAN MP, 0.3, you)

// ---- Settings ---------------------------------------------------------------
static const int   REMOTE_MODEL = 105;       // skin of the remote player (ped model id)
static const int   STREAM_GAME_REQUIRED = 2; // flag for CStreaming::RequestModel
static const float SNAP_DISTANCE = 12.0f;    // farther than this: teleport the remote ped
static const float ARRIVE_DISTANCE = 0.8f;   // closer than this: stand still and face heading

// lanmp.txt: empty or "host" -> this phone hosts. An IP like 192.168.43.1 -> join it.
static const char* CFG_PATHS[] = {
    "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/lanmp.txt",
    "/sdcard/Android/data/com.rockstargames.gtasa/files/lanmp.txt",
    "/sdcard/lanmp.txt",
};

// ---- Shared state -------------------------------------------------------------
static PlayerState g_local;
static PlayerState g_remote;
static float g_remoteSpeed = 0.0f;           // units per second, measured from packets
static bool g_remoteValid = false;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;

static CPed* g_remotePed = NULL;
static CVector g_lastGoal(0.0f, 0.0f, 0.0f);
static int g_lastMove = -1;

static double NowSeconds()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static bool ReadConfig(char* out, size_t n)
{
    out[0] = 0;
    for (size_t i = 0; i < sizeof(CFG_PATHS) / sizeof(CFG_PATHS[0]); ++i)
    {
        FILE* f = fopen(CFG_PATHS[i], "r");
        if (!f) continue;
        if (fgets(out, (int)n, f))
        {
            size_t l = strlen(out);
            while (l > 0 && (out[l-1] == '\n' || out[l-1] == '\r' || out[l-1] == ' ')) out[--l] = 0;
        }
        fclose(f);
        logger->Info("Config read from %s", CFG_PATHS[i]);
        return true;
    }
    return false;
}

// ---- Network thread (~20 Hz) ----------------------------------------------------
static void* NetThread(void*)
{
    char cfg[64];
    ReadConfig(cfg, sizeof(cfg));
    bool host = (cfg[0] == 0 || strcmp(cfg, "host") == 0);

    bool ok = host ? NetHost(LAN_PORT) : NetJoin(cfg, LAN_PORT);
    logger->Info("%s on port %d: %s", host ? "Hosting" : "Joining", (int)LAN_PORT, ok ? "OK" : "FAILED");
    if (!ok) return NULL;

    uint32_t seq = 0;
    bool havePrev = false;
    float px = 0, py = 0, pz = 0;
    double prevTime = 0;

    for (;;)
    {
        pthread_mutex_lock(&g_mx);
        PlayerState s = g_local;
        pthread_mutex_unlock(&g_mx);
        s.type = PKT_STATE;
        s.seq = ++seq;
        NetSend(s);

        PlayerState in;
        if (NetPoll(in))
        {
            double now = NowSeconds();
            float speed = 0.0f;
            if (havePrev && now > prevTime)
            {
                float dx = in.x - px, dy = in.y - py, dz = in.z - pz;
                speed = sqrtf(dx*dx + dy*dy + dz*dz) / (float)(now - prevTime);
            }
            havePrev = true; px = in.x; py = in.y; pz = in.z; prevTime = now;

            pthread_mutex_lock(&g_mx);
            g_remote = in;
            g_remoteSpeed = speed;
            g_remoteValid = true;
            pthread_mutex_unlock(&g_mx);
        }
        usleep(50 * 1000);
    }
    return NULL;
}

// ---- Game side -------------------------------------------------------------------
static void ReadLocalPlayer()
{
    CPlayerPed* me = FindPlayerPed(0);
    if (!me) return;

    CVector pos = me->GetPosition();
    float hp = me->m_fHealth;
    if (hp < 0.0f) hp = 0.0f;
    if (hp > 255.0f) hp = 255.0f;

    pthread_mutex_lock(&g_mx);
    g_local.x = pos.x;
    g_local.y = pos.y;
    g_local.z = pos.z;
    g_local.heading = me->m_fCurrentRotation;
    g_local.health = (uint8_t)hp;
    pthread_mutex_unlock(&g_mx);
}

static void ApplyRemotePlayer(const PlayerState& r, float speed)
{
    CVector target(r.x, r.y, r.z);

    if (!g_remotePed)
    {
        // Blocking load is fine for a one-time spawn
        CStreaming::RequestModel(REMOTE_MODEL, STREAM_GAME_REQUIRED);
        CStreaming::LoadAllRequestedModels(false);
        g_remotePed = CPopulation::AddPed(PED_TYPE_CIVMALE, REMOTE_MODEL, target, false);
        if (!g_remotePed)
        {
            logger->Error("Could not spawn the remote ped");
            return;
        }
        g_remotePed->m_nCreatedBy = PED_MISSION;   // keep the game from despawning it
        g_lastMove = -1;
        logger->Info("Remote ped spawned");
        return;
    }

    CVector& p = g_remotePed->GetPosition();
    float dx = target.x - p.x, dy = target.y - p.y, dz = target.z - p.z;
    float dist = sqrtf(dx*dx + dy*dy + dz*dz);

    // Too far away (teleport, respawn, first sync): jump there
    if (dist > SNAP_DISTANCE)
    {
        p = target;
        g_lastMove = -1;
        return;
    }

    if (dist > ARRIVE_DISTANCE)
    {
        // Walk/run/sprint to the friend's position with the game's own animations.
        // The speed follows the friend's speed, and speeds up if we are lagging behind.
        int move = PEDMOVE_WALK;
        if (speed > 5.5f || dist > 6.0f)      move = PEDMOVE_SPRINT;
        else if (speed > 2.5f || dist > 3.0f) move = PEDMOVE_RUN;

        CTaskManager& tm = g_remotePed->m_pIntelligence->m_TaskMgr;
        CTask* current = tm.m_aPrimaryTasks[TASK_PRIMARY_PRIMARY];

        float gx = target.x - g_lastGoal.x, gy = target.y - g_lastGoal.y, gz = target.z - g_lastGoal.z;
        float goalMoved = sqrtf(gx*gx + gy*gy + gz*gz);

        // Re-issue the task only when needed (no task, new goal, or new speed)
        if (!current || goalMoved > 1.0f || move != g_lastMove)
        {
            tm.SetTask(new CTaskSimpleGoToPoint(move, target, 0.5f, false, false), TASK_PRIMARY_PRIMARY, false);
            g_lastGoal = target;
            g_lastMove = move;
        }
    }
    else
    {
        // Arrived: stand and face the same way as the friend
        g_remotePed->m_fCurrentRotation = r.heading;
        g_remotePed->m_fAimingRotation = r.heading;
    }
}

static void OnGameProcess()
{
    ReadLocalPlayer();

    pthread_mutex_lock(&g_mx);
    PlayerState remote = g_remote;
    float speed = g_remoteSpeed;
    bool valid = g_remoteValid;
    pthread_mutex_unlock(&g_mx);

    if (valid) ApplyRemotePlayer(remote, speed);
}

ON_MOD_LOAD()
{
    logger->SetTag("GTASA LAN MP");
    memset(&g_local, 0, sizeof(g_local));
    memset(&g_remote, 0, sizeof(g_remote));

    Events::gameProcessEvent += OnGameProcess;

    pthread_t t;
    pthread_create(&t, NULL, NetThread, NULL);
}
