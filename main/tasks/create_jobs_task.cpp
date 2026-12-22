#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mining.h"
#include "nvs_config.h"

#include "global_state.h"
#include "create_jobs_task.h"
#include "can_sender.h"
#include "can_master_task.h"

#include "boards/board.h"
#include "macros.h"
#include "system.h"

#define PRIMARY 0
#define SECONDARY 1

static const char *TAG = "create_jobs_task";
static uint32_t s_session_seed = 0; ///< effective salt of the running session (0 = disabled)
static bool s_seed_per_job = false; ///< fresh salt + chaotic stream on every new pool job template
static volatile bool s_seed_refresh_pending = false;

// Per-job mode: deterministic chaotic extranonce_2 stream. fmix64 (MurmurHash3
// finalizer) is a bijection on 64 bits, and the SplitMix64 gamma increment is
// too, so a given state always maps to a distinct 64-bit output. We only use
// the low 32 bits, where birthday collisions become possible again, so the
// recent window is kept to exclude them.
#define RECENT_EN2_SIZE 128
static uint64_t s_mix_state = 0;
static uint32_t s_recent_en2[RECENT_EN2_SIZE] = {};
static size_t s_recent_pos = 0;
static size_t s_recent_count = 0;

static inline uint64_t fmix64(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static void resetEn2Stream(uint64_t state)
{
    s_mix_state = state;
    s_recent_pos = 0;
    s_recent_count = 0;
}

// Next value of the stream, guaranteed different from the last RECENT_EN2_SIZE.
static uint32_t nextMixedExtranonce2()
{
    uint32_t v = (uint32_t) fmix64(s_mix_state += 0x9e3779b97f4a7c15ULL);

    // Only 32 of the mixer's 64 bits are used; probe past a rare collision.
    // The guard exceeds the ring size, so a free value is always found.
    for (int guard = 0; guard < RECENT_EN2_SIZE + 32; guard++, v++) {
        bool seen = false;
        for (size_t i = 0; i < s_recent_count; i++) {
            if (s_recent_en2[i] == v) { seen = true; break; }
        }
        if (!seen) break;
    }

    s_recent_en2[s_recent_pos] = v;
    s_recent_pos = (s_recent_pos + 1) % RECENT_EN2_SIZE;
    if (s_recent_count < RECENT_EN2_SIZE) s_recent_count++;
    return v;
}

uint32_t getSessionSeedValue() { return s_session_seed; }

void requestSessionSeedRefresh()
{
    // Only the create_jobs_task loop owns the seed/stream state, so the stratum
    // tasks just raise a flag and wake it up. No config mutex here.
    if (!s_seed_per_job) {
        return;
    }
    s_seed_refresh_pending = true;
    trigger_job_creation();
}

pthread_mutex_t job_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;

pthread_mutex_t current_stratum_job_mutex = PTHREAD_MUTEX_INITIALIZER;

// ============================================================================
// MiningInfoBase - abstract interface for protocol-agnostic job construction
// ============================================================================

MiningInfoBase::~MiningInfoBase() {}

// ============================================================================
// MiningInfoV1 - Stratum V1 job construction
// ============================================================================

class MiningInfoV1 : public MiningInfoBase {
  public:
    mining_notify *current_job = nullptr;

    char *extranonce_str = nullptr;
    int extranonce_2_len = 0;

    char *next_extranonce_str = nullptr;
    int next_extranonce_2_len = 0;

    uint32_t stratum_difficulty = 8192;
    uint32_t active_stratum_difficulty = 8192;
    uint32_t version_mask = 0;

  public:
    MiningInfoV1()
    {
        current_job = (mining_notify *) CALLOC(1, sizeof(mining_notify));
    }

    ~MiningInfoV1() override
    {
        safe_free(extranonce_str);
        safe_free(next_extranonce_str);
        if (current_job) {
            safe_free(current_job->job_id);
            safe_free(current_job->coinbase_1);
            safe_free(current_job->coinbase_2);
            free(current_job);
        }
    }

    // --- MiningInfoBase interface ---

    bm_job* buildBmJob(uint32_t extranonce_2, int pool_id, uint32_t asic_diff) override
    {
        // generate extranonce2 hex string
        char extranonce_2_str[extranonce_2_len * 2 + 1]; // +1 zero termination
        snprintf(extranonce_2_str, sizeof(extranonce_2_str), "%0*lx", (int) extranonce_2_len * 2, (unsigned long) extranonce_2);

        // generate coinbase tx
        int coinbase_tx_len = strlen(current_job->coinbase_1) + strlen(extranonce_str) + strlen(extranonce_2_str) +
                              strlen(current_job->coinbase_2);
        char *coinbase_tx = (char *) MALLOC(coinbase_tx_len + 1);
        snprintf(coinbase_tx, coinbase_tx_len + 1, "%s%s%s%s", current_job->coinbase_1, extranonce_str,
                 extranonce_2_str, current_job->coinbase_2);

        // calculate merkle root
        char merkle_root[65];
        calculate_merkle_root_hash(coinbase_tx, current_job->_merkle_branches, current_job->n_merkle_branches,
                                   merkle_root);
        free(coinbase_tx);

        // we need malloc because we will save it in the job array
        bm_job *next_job = (bm_job *) MALLOC(sizeof(bm_job));
        construct_bm_job(current_job, merkle_root, version_mask, next_job);
        next_job->jobid = strdup(current_job->job_id);
        next_job->extranonce2 = strdup(extranonce_2_str);
        next_job->pool_diff = active_stratum_difficulty;
        next_job->pool_id = pool_id;
        next_job->asic_diff = asic_diff;

        return next_job;
    }

    bool isValid() const override
    {
        // a job needs both the notify and the extranonce1 from the subscribe result.
        // After invalidate() a mining.notify can arrive without a usable subscribe
        // result (e.g. malformed response), which would crash buildBmJob().
        return current_job->ntime != 0 && extranonce_str && current_job->job_id && current_job->coinbase_1 &&
               current_job->coinbase_2;
    }

    bool isNewWork(uint32_t &last_ntime) const override
    {
        if (last_ntime != current_job->ntime) {
            last_ntime = current_job->ntime;
            return true;
        }
        return false;
    }

    const char* getJobId() const override
    {
        return current_job->job_id;
    }

    uint32_t getActiveDifficulty() const override
    {
        return active_stratum_difficulty;
    }

    uint32_t getVersionMask() const override
    {
        return version_mask;
    }

    void invalidate() override
    {
        // mark as invalid
        current_job->ntime = 0;
        safe_free(extranonce_str);
        safe_free(next_extranonce_str);
        safe_free(current_job->job_id);
        safe_free(current_job->coinbase_1);
        safe_free(current_job->coinbase_2);
    }

    // --- V1-specific methods ---

    void set_version_mask(uint32_t mask)
    {
        version_mask = mask;
    }

    bool set_difficulty(uint32_t difficulty)
    {
        // new difficulty?
        bool is_new = stratum_difficulty != difficulty;

        // set difficulty
        stratum_difficulty = difficulty;
        return is_new;
    }

    void set_enonce(char *enonce, int enonce2_len)
    {
        safe_free(extranonce_str);

        extranonce_str = strdup(enonce);
        extranonce_2_len = enonce2_len;
    }

    void set_next_enonce(char *enonce, int enonce2_len)
    {
        safe_free(next_extranonce_str);

        next_extranonce_str = strdup(enonce);
        next_extranonce_2_len = enonce2_len;
    }

    void create_job_mining_notify(mining_notify *notify)
    {
        // do we have a pending extranonce switch?
        if (next_extranonce_str) {
            safe_free(extranonce_str);
            extranonce_str = strdup(next_extranonce_str);
            extranonce_2_len = next_extranonce_2_len;
            safe_free(next_extranonce_str);
            next_extranonce_2_len = 0;
        }

        safe_free(current_job->job_id);
        safe_free(current_job->coinbase_1);
        safe_free(current_job->coinbase_2);

        // copy trivial types
        memcpy(current_job, notify, sizeof(mining_notify));
        // duplicate dynamic strings with unknown length
        current_job->job_id = strdup(notify->job_id);
        current_job->coinbase_1 = strdup(notify->coinbase_1);
        current_job->coinbase_2 = strdup(notify->coinbase_2);

        // set active difficulty with the mining.notify command
        active_stratum_difficulty = stratum_difficulty;
    }
};

// Global mining info instances - one per pool slot
static MiningInfoV1 s_miningInfoV1[StratumManager::MAX_POOLS] = {};
MiningInfoBase* miningInfo[StratumManager::MAX_POOLS] = {
    &s_miningInfoV1[0], &s_miningInfoV1[1], &s_miningInfoV1[2], &s_miningInfoV1[3],
    &s_miningInfoV1[4], &s_miningInfoV1[5], &s_miningInfoV1[6], &s_miningInfoV1[7]};

#define min(a, b) ((a < b) ? (a) : (b))
#define max(a, b) ((a > b) ? (a) : (b))

static void create_job_timer(TimerHandle_t xTimer)
{
    pthread_mutex_lock(&job_mutex);
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_mutex);
}

void trigger_job_creation()
{
    pthread_mutex_lock(&job_mutex);
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_mutex);
}

// Ensure miningInfo[pool] points to the V1 instance.
// Called by all V1 free functions to handle mixed-protocol fallback
// (e.g., pool was SV2 and switched to V1 - miningInfo might still
// point to a V2 instance from create_jobs_sv2.cpp).
static MiningInfoV1* ensureV1(int pool)
{
    if (miningInfo[pool] != &s_miningInfoV1[pool]) {
        // Reset to V1 instance (V2 instances are owned by create_jobs_sv2.cpp)
        s_miningInfoV1[pool].invalidate();
        miningInfo[pool] = &s_miningInfoV1[pool];
    }
    return &s_miningInfoV1[pool];
}

void create_job_set_version_mask(int pool, uint32_t mask)
{
    PThreadGuard g(current_stratum_job_mutex);
    ensureV1(pool)->set_version_mask(mask);
}

bool create_job_set_difficulty(int pool, uint32_t difficulty)
{
    PThreadGuard g(current_stratum_job_mutex);
    return ensureV1(pool)->set_difficulty(difficulty);
}

void create_job_set_enonce(int pool, char *enonce, int enonce2_len)
{
    PThreadGuard g(current_stratum_job_mutex);
    ensureV1(pool)->set_enonce(enonce, enonce2_len);
}

void set_next_enonce(int pool, char *enonce, int enonce2_len)
{
    PThreadGuard g(current_stratum_job_mutex);
    ensureV1(pool)->set_next_enonce(enonce, enonce2_len);
}

void create_job_mining_notify(int pool, mining_notify *notify, bool abandonWork)
{
    {
        PThreadGuard g(current_stratum_job_mutex);
        // clear jobs for pool
        if (abandonWork) {
            asicJobs.cleanJobs(pool);
        }
        ensureV1(pool)->create_job_mining_notify(notify);
    }
    // mining.notify is a new template (coinbase/merkle/ntime): safe point for
    // a fresh salt + chaotic stream when per-job seeding is enabled.
    requestSessionSeedRefresh();
    trigger_job_creation();
}

void create_job_invalidate(int pool)
{
    PThreadGuard g(current_stratum_job_mutex);
    miningInfo[pool]->invalidate();
    asicJobs.cleanJobs(pool);
}

void create_jobs_task(void *pvParameters)
{
    Board *board = SYSTEM_MODULE.getBoard();
    Asic *asics = board->getAsics();

    ESP_LOGI(TAG, "ASIC Job Interval: %d ms", board->getAsicJobIntervalMs());
    SYSTEM_MODULE.notifyMiningStarted();
    ESP_LOGI(TAG, "ASIC Ready!");

    // Create the timer
    TimerHandle_t job_timer = xTimerCreate(TAG, pdMS_TO_TICKS(board->getAsicJobIntervalMs()), pdTRUE, NULL, create_job_timer);

    if (job_timer == NULL) {
        ESP_LOGE(TAG, "Failed to create timer");
        return;
    }

    // Start the timer
    if (xTimerStart(job_timer, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start timer");
        return;
    }

    uint32_t last_ntime[StratumManager::MAX_POOLS]{0};
    uint64_t last_submit_time = 0;
    uint32_t extranonce_2 = 0;

    // Optional session seed. sess_seed_job is a sub-mode: on every new pool job
    // template the salt and the deterministic chaotic stream are refreshed (the
    // template changes prevhash/merkle/ntime, so the new coinbase space cannot
    // collide with work already sent to the ASICs).
    s_session_seed = 0;
    s_seed_per_job = Config::isSessionSeedPerJobEnabled();
    s_seed_refresh_pending = false;
    if (Config::isSessionSeedEnabled() || s_seed_per_job) {
        // Per-job mode always starts random; a fixed configured seed would
        // only be meaningful for the single boot-time session.
        uint32_t configured = s_seed_per_job ? 0 : Config::getSessionSeed();
        s_session_seed = configured ? configured : esp_random();
        // Independent start for the counter: with an 8-byte SV2 extranonce the
        // upper half carries s_session_seed as salt, so reusing it here made
        // both halves track each other ([seed][seed + tick]). Keep them
        // unrelated.
        if (s_seed_per_job) {
            resetEn2Stream(((uint64_t) esp_random() << 32) | esp_random());
            extranonce_2 = nextMixedExtranonce2();
        } else {
            extranonce_2 = esp_random();
        }
        ESP_LOGI(TAG, "Session seed enabled: salt=0x%08lx%s, extranonce_2 starts at 0x%08lx%s",
                 (unsigned long) s_session_seed, configured ? " (configured)" : " (auto)",
                 (unsigned long) extranonce_2,
                 s_seed_per_job ? ", chaotic stream, refresh on every new job" : "");
    }

    // CAN: per-slave rolling counters (upper 7 bits = slave_id, lower 25 = counter)
    uint32_t slave_counters[CAN_SLAVE_MAX] = {0};

    int lastJobInterval = board->getAsicJobIntervalMs();

    while (1) {
        if (POWER_MANAGEMENT_MODULE.isShutdown()) {
            ESP_LOGW(TAG, "suspended");
            vTaskSuspend(NULL);
        }
        pthread_mutex_lock(&job_mutex);
        pthread_cond_wait(&job_cond, &job_mutex); // Wait for the timer or external trigger
        pthread_mutex_unlock(&job_mutex);

        // A new pool job template arrived: refresh the salt and restart the
        // deterministic chaotic stream. The new prevhash/merkle/ntime makes
        // this a genuinely new hash space, so no duplicate work is produced.
        if (s_seed_refresh_pending) {
            s_seed_refresh_pending = false;
            s_session_seed = esp_random(); // salt for the upper 4 bytes (SV2 extended)
            // Log the mixer state: the whole remaining sequence is replayable
            // from it when investigating a rejected share.
            uint64_t mix = ((uint64_t) esp_random() << 32) | esp_random();
            resetEn2Stream(mix);
            extranonce_2 = nextMixedExtranonce2();
            ESP_LOGI(TAG, "Session seed refreshed on new job: salt=0x%08lx, extranonce_2=0x%08lx, mix=0x%llx",
                     (unsigned long) s_session_seed, (unsigned long) extranonce_2,
                     (unsigned long long) mix);
        }

        // job interval changed via UI
        if (board->getAsicJobIntervalMs() != lastJobInterval) {
            xTimerChangePeriod(job_timer, pdMS_TO_TICKS(board->getAsicJobIntervalMs()), 0);
            lastJobInterval = board->getAsicJobIntervalMs();
            continue;
        }

        bm_job *next_job = nullptr;
        int active_pool = 0;
        char active_pool_str[16] = "";

        if (!STRATUM_MANAGER) {
            continue;
        }

        // select pool to mine for
        active_pool = STRATUM_MANAGER->getNextActivePool();
        snprintf(active_pool_str, sizeof(active_pool_str), "P%u", (unsigned) (active_pool + 1));

        { // scope for mutex
            PThreadGuard g(current_stratum_job_mutex);

            // set current pool data
            MiningInfoBase *mi = miningInfo[active_pool];

            if (!mi->isValid() || !asics) {
                continue;
            }

            if (mi->isNewWork(last_ntime[active_pool])) {
                ESP_LOGI(TAG, "(%s) New Work Received %s", active_pool_str, mi->getJobId());
            }

            uint32_t asic_diff = STRATUM_MANAGER->selectAsicDiff(active_pool, mi->getActiveDifficulty());
            next_job = mi->buildBmJob(extranonce_2, active_pool, asic_diff);
        } // mutex

        // set asic difficulty
        asics->setJobDifficultyMask(next_job->asic_diff);

        uint64_t current_time = esp_timer_get_time();
        if (last_submit_time) {
            ESP_LOGD(TAG, "(%s) job interval %dms", active_pool_str, (int) ((current_time - last_submit_time) / 1e3));
        }
        last_submit_time = current_time;

        int asic_job_id = asics->sendWork(extranonce_2, next_job);

        ESP_LOGD(TAG, "(%s) Sent Job (%d): %02X", active_pool_str, active_pool, asic_job_id);

        // save job
        asicJobs.storeJob(next_job, asic_job_id);

        // In per-job mode take the next value of the deterministic fmix64
        // stream (chaotic, checked against the recent window). The pool only
        // requires unique prefix+extranonce2, and the stream is seeded anew on
        // every new template, so no TRNG call is needed in the hot loop.
        // Plain seeding keeps the original +1 cadence.
        if (s_seed_per_job) {
            extranonce_2 = nextMixedExtranonce2();
        } else {
            extranonce_2++;
        }

        // --- CAN: send raw job to each slave ---
        for (uint8_t slave = 0; slave < CAN_SLAVE_MAX; slave++) {
            if (!can_master_is_slave_active(slave)) continue;
            uint32_t e2 = can_make_extranonce2(slave, slave_counters[slave]++);

            bm_job *slave_job = nullptr;
            {
                PThreadGuard g(current_stratum_job_mutex);
                MiningInfoBase *mi = miningInfo[active_pool];
                if (mi->isValid()) {
                    uint32_t asic_diff = STRATUM_MANAGER->selectAsicDiff(active_pool, mi->getActiveDifficulty());
                    slave_job = mi->buildBmJob(e2, active_pool, asic_diff);
                }
            }

            if (slave_job) {
                can_send_raw_job(slave, (uint8_t) asic_job_id, slave_job);
                slaveAsicJobs[slave].storeJob(slave_job, asic_job_id);
                // slaveAsicJobs owns slave_job now — do not free here
            }
        }

    }

}
