/* Owner boundaries which require deterministic queue pressure or equal timestamps. */
#include "../src/history.c"
#include <assert.h>
#include <ftw.h>

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static void test_loss_attribution(void)
{
    history_source source = {.instance = "meter", .name = "meter", .run = 1};
    history_row points[] = {
        {.key = "a", .type = PC_VALUE_F64}, {.key = "b", .type = PC_VALUE_F64}, {.key = "c", .type = PC_VALUE_F64}
    };
    history_observe(&source, points, 3);
    /* Reserve the remaining queue budget so the next two points take the real drop path. */
    size_t before = q.bytes;
    q.bytes = QUEUE_BYTES;
    points[0].observed_ms = 1000; points[1].observed_ms = 2000;
    history_observe(&source, points, 2);
    q.bytes = before;
    for (size_t i = 0; i < 3; i++) points[i].observed_ms = 3000;
    history_observe(&source, points, 3);
    before = q.bytes; q.bytes = QUEUE_BYTES;
    points[0].observed_ms = 4000; history_observe(&source, points, 1); q.bytes = before;
    points[0].observed_ms = 5000; history_observe(&source, points, 1);
    history_owner_poll(gw_now_ms());
    assert(!hs_commit(own.store));
    assert(q.dropped_samples == 3 && own.unattributed_drops == 0);
    hs_stats stats; hs_get_stats(own.store, &stats); assert(stats.dropped == 3);
    char dataset[33]; assert(!hs_dataset_find_source(own.store, source.instance, dataset));
    for (unsigned i = 0; i < 3; i++) {
        uint32_t sid; assert(!hs_series_lookup(own.store, dataset, points[i].key, &sid));
        hs_latest_info latest; assert(!hs_latest(own.store, sid, &latest));
        assert(latest.dropped == 2 - i);
        hs_query_in in = {.sid = sid, .from_ms = 0, .to_ms = 6000, .level = HS_LEVEL_RAW};
        hs_query_out out; assert(!hs_query(own.store, &in, &out));
        unsigned count = 0;
        for (size_t k = 0; k < out.interval_count; k++) {
            if (out.intervals[k].kind != HS_QI_DROPPED) continue;
            int64_t at = i ? 2000 : count ? 4000 : 1000;
            assert(out.intervals[k].start_ms == at && out.intervals[k].end_ms == at);
            count++;
        }
        assert(count == 2 - i); hs_query_free(&out);
    }
}

static void test_gap_union(void)
{
    hs_interval intervals[] = {{0, 100, HS_QI_DROPPED, 1, 1}, {60, 500, HS_QI_GAP, 1, 2},
                               {80, 90, HS_QI_EPOCH, 2, 1}, {510, 900, HS_QI_GAP, 2, 2}};
    hs_query_out q = {.intervals = intervals, .interval_count = 4};
    size_t index = 0; int64_t a, b;
    assert(next_gap(&q, &index, 40, 520, &a, &b) && a == 40 && b == 500);
    assert(next_gap(&q, &index, 40, 520, &a, &b) && a == 510 && b == 520);
    assert(!next_gap(&q, &index, 40, 520, &a, &b));

    char ds[33], id[33]; uint32_t sid;
    assert(!hs_dataset_create(own.store, "gap", ds));
    assert(!hs_series_add(own.store, ds, "a", "a", "", PC_VALUE_F64, id, &sid));
    assert(!hs_series_contract(own.store, sid, 1000, 8000));
    hs_sample x = {.sid = sid, .schema_rev = 1, .epoch = 1, .seq = 1, .type = PC_VALUE_F64, .has_value = 1};
    assert(!hs_append(own.store, &x, 1, 0));
    x.seq++; x.observed_ms = 3600000;
    assert(!hs_append(own.store, &x, 1, 3600000) && !hs_commit(own.store));
    hs_series_info info; assert(!hs_series_info_get(own.store, sid, &info));
    cJSON *context = series_summary(sid, &info, 60000, 120000);
    assert(cJSON_GetObjectItem(context, "gapMs")->valuedouble == 60000); cJSON_Delete(context);
}

static void test_raw_cursor(int many)
{
    char dataset[33], ids[2][33]; uint32_t sids[2];
    assert(!hs_dataset_create(own.store, "stream", dataset));
    int samples = many ? 120 : 5, limit = many ? 128 : 2;
    int64_t t = wall_ms() - 10000;
    for (int i = 0; i < 2; i++) {
        const char *key = i ? "b" : "a";
        assert(!hs_series_add(own.store, dataset, key, key, "", PC_VALUE_F64, ids[i], &sids[i]));
        for (int j = 0; j < samples; j++) {
            hs_sample x = {.sid = sids[i], .schema_rev = 1, .type = PC_VALUE_F64, .epoch = 1 + (j >= samples / 2),
                           .observed_ms = t, .has_value = 1, .value = j};
            x.seq = 1 + (uint64_t)(j < samples / 2 ? j : j - samples / 2);
            assert(!hs_append(own.store, &x, 1, t));
        }
    }
    assert(!hs_commit(own.store));
    /* Also exercise a cursor issued by the previous release. */
    char cursor[400];
    snprintf(cursor, sizeof(cursor), "h1:%lld:%lld:0:raw:%d:%s,%s", (long long)t, (long long)t + 1, limit, ids[0], ids[1]);
    int seen[2] = {0}, pages = 0;
    tool_limits budget = tool_extended;
    if (many) { budget.bytes = 1800; budget.queries = samples * 2; }
    do {
        cJSON *request = cJSON_CreateObject(), *out = NULL;
        cJSON_AddStringToObject(request, "cursor", cursor);
        assert(tool_query(request, &budget, &out) == 200); cJSON_Delete(request);
        int added = 0;
        for (int i = 0; i < 2; i++) {
            cJSON *series = cJSON_GetArrayItem(cJSON_GetObjectItem(out, "series"), i);
            cJSON *rows = cJSON_GetObjectItem(series, "rows"), *row;
            assert(cJSON_GetArraySize(rows) <= limit);
            cJSON_ArrayForEach(row, rows) {
                assert(cJSON_GetArrayItem(row, 1)->valuedouble == seen[i]++);
                added++;
            }
        }
        assert(added > 0); pages++;
        const char *next = jtext(out, "nextCursor");
        if (next) assert(strncmp(next, "h2:", 3) == 0 && strcmp(next, cursor));
        snprintf(cursor, sizeof(cursor), "%s", next ? next : "");
        cJSON_Delete(out);
    } while (*cursor);
    assert(pages > 1 && seen[0] == samples && seen[1] == samples);
}

int main(void)
{
    char root[] = "/tmp/gw-history-owner-XXXXXX"; assert(mkdtemp(root));
    assert(!setenv("GW_HISTORY_DIR", root, 1));
    assert(!setenv("GW_HISTORY_FLASH_SYS", "/nonexistent-history-owner-fixture", 1));
    history_owner_start(NULL); assert(own.state == ST_READY);
    test_loss_attribution(); test_gap_union(); test_raw_cursor(0);
    memset(&turn_use, 0, sizeof(turn_use)); test_raw_cursor(1);
    history_owner_stop();
    assert(!nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS));
    puts("test_history_owner: ok");
    return 0;
}
