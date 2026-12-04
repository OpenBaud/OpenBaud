/* Runs the real connector state machine against pipes; no Codex/model calls. */
#include <assert.h>
#include "../src/codex_conn.c"

static char last_event[80];
static char *last_payload;
static char *last_tool_delta, *last_completed_item;
static int response_fd;
static char *completion;
static int completion_status;
static uint64_t completion_cookie;
static int completions, turn_errors;

void httpd_complete(uint64_t cookie, int status, const char *json)
{
    free(completion); completion = strdup(json);
    completion_status = status; completion_cookie = cookie;
    completions++;
}

void httpd_broadcast(const char *event, const char *json)
{
    snprintf(last_event, sizeof(last_event), "%s", event);
    /* conn_state follows turn_error; retain the latter for assertions. */
    if (!strcmp(event, "turn_error")) {
        turn_errors++;
        free(last_payload);
        last_payload = strdup(json);
    }
    if (!strcmp(event, "cmd_delta")) {
        free(last_tool_delta);
        last_tool_delta = strdup(json);
    } else if (!strcmp(event, "item_completed")) {
        free(last_completed_item);
        last_completed_item = strdup(json);
    }
}

static cJSON *read_response(void)
{
    char line[128 * 1024];
    size_t n = 0;
    while (n + 1 < sizeof(line)) {
        assert(flush_tx() == 0);
        ssize_t got = read(response_fd, line + n, 1);
        assert(got == 1);
        if (line[n++] == '\n') break;
    }
    line[n] = '\0';
    cJSON *m = cJSON_Parse(line);
    assert(m);
    return m;
}

static void expect_no_response(void)
{
    assert(flush_tx() == 0);
    struct pollfd fd = { .fd = response_fd, .events = POLLIN };
    assert(poll(&fd, 1, 20) == 0);
}

static void request_approval(int id)
{
    char frame[512];
    snprintf(frame, sizeof(frame),
        "{\"id\":%d,\"method\":\"item/commandExecution/requestApproval\","
        "\"params\":{\"threadId\":\"thread-a\",\"command\":\"echo test\"}}", id);
    handle_frame(cJSON_Parse(frame));
}

static void test_approvals(void)
{
    for (int i = 0; i < 12; i++) {
        request_approval(i);
        assert(!strcmp(last_event, "approval_request"));
        assert(appr_any_pending());
        char key[GW_SECURITY_ID_LEN + 1];
        memcpy(key, appr_find(i)->key, sizeof(key));
        if (i % 3 == 0) {
            assert(cx_answer_approval(i, key, "accept", 71) == 0);
            mailbox_drain();
            assert(completion_status == 200 && completion_cookie == 71);
            cJSON *r = read_response();
            assert(jnum(r, "id") == i);
            assert(!strcmp(jstr(cJSON_GetObjectItem(r, "result"), "decision"), "accept"));
            cJSON_Delete(r);
            /* Duplicate clicks and late resolved notifications must be harmless. */
            assert(cx_answer_approval(i, key, "accept", 72) == 0);
            mailbox_drain();
            assert(completion_status == 409 && completion_cookie == 72);
            expect_no_response();
        } else if (i % 3 == 1) {
            appr_find(i)->expire_ms = 0;
            assert(cx_answer_approval(i, key, "accept", 73) == 0);
            mailbox_drain();
            assert(completion_status == 409 && completion_cookie == 73);
            expect_no_response();
            approval_tick();
            cJSON *r = read_response();
            assert(jnum(r, "id") == i);
            assert(!strcmp(jstr(cJSON_GetObjectItem(r, "result"), "decision"), "decline"));
            cJSON_Delete(r);
        } else {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddNumberToObject(p, "requestId", i);
            handle_approval_resolved(p);
            cJSON_Delete(p);
            expect_no_response();
        }
        assert(!appr_any_pending());
        assert(!appr_find(i));
    }
    request_approval(15);
    char previous[GW_SECURITY_ID_LEN + 1];
    memcpy(previous, appr_find(15)->key, sizeof(previous));
    memset(g.appr, 0, sizeof(g.appr)); /* The connector clears approvals on disconnect. */
    request_approval(15);
    assert(strcmp(previous, appr_find(15)->key));
    assert(!cx_answer_approval(15, previous, "accept", 74)); mailbox_drain();
    assert(completion_status == 409 && completion_cookie == 74 && appr_find(15));
    expect_no_response();
    assert(!cx_answer_approval(15, appr_find(15)->key, "decline", 75)); mailbox_drain();
    cJSON_Delete(read_response());
    /* The cap applies to simultaneous pending requests, not lifetime count. */
    for (int i = 20; i < 24; i++) request_approval(i);
    request_approval(24);
    cJSON *r = read_response();
    assert(jnum(r, "id") == 24);
    assert(!strcmp(jstr(cJSON_GetObjectItem(r, "result"), "decision"), "decline"));
    cJSON_Delete(r);
    memset(g.appr, 0, sizeof(g.appr));
    puts("PASS approval identity, expiry before timer dispatch, duplicate rejection and pending cap");
}

static void test_permission_approvals(void)
{
    const char *request = "{\"id\":314,\"method\":\"item/permissions/requestApproval\",\"params\":{\"threadId\":\"thread-a\",\"permissions\":{\"network\":{\"enabled\":true},\"fileSystem\":{\"write\":[\"/temporary/test\"]}}}}";
    handle_frame(cJSON_Parse(request));
    assert(appr_find(314)->permission_request && !appr_find(314)->allow_session);
    assert(strstr(appr_find(314)->details, "/temporary/test"));
    assert(cx_answer_approval(314, appr_find(314)->key, "accept", 76) == 0); mailbox_drain();
    cJSON *r = read_response(), *result = cJSON_GetObjectItem(r, "result");
    assert(!strcmp(jstr(result, "scope"), "turn") && !cJSON_GetObjectItem(result, "decision"));
    assert(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(result, "permissions"), "network"), "enabled")));
    cJSON_Delete(r);
    handle_frame(cJSON_Parse(request)); appr_find(314)->expire_ms = 0; approval_tick();
    r = read_response(); result = cJSON_GetObjectItem(r, "result");
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(result, "permissions")) == 0); cJSON_Delete(r);
    handle_frame(cJSON_Parse(request));
    assert(!cx_answer_approval(314, appr_find(314)->key, "acceptForSession", 77)); mailbox_drain();
    assert(completion_status == 400 && completion_cookie == 77 && appr_find(314));
    expect_no_response();
    assert(!cx_answer_approval(314, appr_find(314)->key, "decline", 78)); mailbox_drain();
    r = read_response(); result = cJSON_GetObjectItem(r, "result");
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(result, "permissions")) == 0); cJSON_Delete(r);
    cJSON *large = cJSON_Parse(request), *params = cJSON_GetObjectItem(large, "params");
    char text[17000]; memset(text, 'x', sizeof(text)-1); text[sizeof(text)-1] = 0;
    cJSON_AddStringToObject(params, "reason", text); handle_frame(large);
    r = read_response(); result = cJSON_GetObjectItem(r, "result");
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(result, "permissions")) == 0 && !appr_any_pending()); cJSON_Delete(r);
    handle_frame(cJSON_Parse("{\"id\":99,\"method\":\"unknown/requestApproval\",\"params\":{}}"));
    r = read_response(); assert(cJSON_GetObjectItem(r, "error") && !cJSON_GetObjectItem(r, "result")); cJSON_Delete(r);
    puts("PASS typed permission grants, empty timeout denial, oversized-scope denial and unsupported RPC rejection");
}

static void test_turn(size_t bytes, int error)
{
    char *text = malloc(bytes + 1);
    assert(text);
    size_t i = 0;
    /* UTF-8 content through the HTTP-sized mailbox boundary. */
    for (; i + 3 <= bytes; i += 3) memcpy(text + i, "\xe7\xbd\x91", 3);
    for (; i < bytes; i++) text[i] = 'x';
    text[bytes] = '\0';
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "threadId", "thread-a");
    cJSON_AddStringToObject(params, "text", text);
    g.state = CXS_READY;
    g.started = 1;
    assert(cx_request("turn/start", params, 3000, 77) == 0);
    struct pollfd wake = {.fd=g.wakefd, .events=POLLIN};
    assert(poll(&wake, 1, 0) == 1); /* 入队即唤醒,无轮询延迟 */
    gw_drain(g.wakefd);
    mailbox_drain();
    cJSON *r = read_response();
    assert(!strcmp(jstr(r, "method"), "turn/start"));
    cJSON *input = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "params"), "input");
    assert(!strcmp(jstr(cJSON_GetArrayItem(input, 0), "text"), text));
    long long id = (long long)jnum(r, "id");
    cJSON_Delete(r);
    assert(cx_state_now() == CXS_TURN_RUNNING);
    char frame[512];
    snprintf(frame, sizeof(frame), error ?
        "{\"id\":%lld,\"error\":{\"code\":-1,\"message\":\"turn rejected\"}}" :
        "{\"id\":%lld,\"result\":{\"turn\":{\"id\":\"turn-a\"}}}", id);
    handle_frame(cJSON_Parse(frame));
    assert(completion_cookie == 77);
    if (error) {
        assert(completion_status == 502);
        assert(cx_state_now() == CXS_READY);
        assert(!g.cur_turnId[0]);
        cJSON *e = cJSON_Parse(last_payload);
        assert(e && !strcmp(jstr(e, "threadId"), "thread-a"));
        assert(!strcmp(jstr(e, "message"), "turn rejected"));
        cJSON_Delete(e);
    } else {
        assert(completion_status == 200 && strstr(completion, "turn-a"));
        assert(!strcmp(g.cur_turnId, "turn-a"));
        handle_frame(cJSON_Parse("{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thread-a\",\"turn\":{\"status\":\"completed\"}}}"));
        assert(cx_state_now() == CXS_READY);
    }
    cJSON_Delete(params);
    free(text);
}

static void test_async_edges(void)
{
    g.state = CXS_READY;
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "threadId", "thread-a");
    cJSON_AddStringToObject(params, "text", "interrupt before acknowledgement");
    assert(cx_request("turn/start", params, 1000, 88) == 0);
    mailbox_drain();
    cJSON *m = read_response(); long long id = (long long)jnum(m, "id"); cJSON_Delete(m);
    assert(cx_turn_interrupt("thread-a", NULL) == 0); mailbox_drain();
    expect_no_response(); assert(g.interrupt_pending);
    char frame[256];
    snprintf(frame, sizeof(frame), "{\"id\":%lld,\"result\":{\"turn\":{\"id\":\"turn-a\"}}}", id);
    handle_frame(cJSON_Parse(frame));
    m = read_response();
    assert(!strcmp(jstr(m, "method"), "turn/interrupt"));
    assert(!strcmp(jstr(cJSON_GetObjectItem(m, "params"), "turnId"), "turn-a"));
    assert(!g.interrupt_pending); cJSON_Delete(m); cJSON_Delete(params);
    handle_frame(cJSON_Parse("{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"other-thread\"}}"));
    assert(g.state == CXS_TURN_RUNNING);
    handle_frame(cJSON_Parse("{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thread-a\"}}"));

    assert(cx_request("thread/list", NULL, 50, 99) == 0); mailbox_drain();
    m = read_response(); id = (long long)jnum(m, "id"); cJSON_Delete(m);
    g.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    assert(arm_timer() == 0);
    struct pollfd timer = {.fd=g.timerfd, .events=POLLIN};
    assert(poll(&timer, 1, 200) == 1); gw_drain(g.timerfd); timer_dispatch();
    assert(completion_cookie == 99 && completion_status == 504);
    snprintf(frame, sizeof(frame), "{\"id\":%lld,\"result\":{}}", id);
    handle_frame(cJSON_Parse(frame));
    assert(completion_status == 504);
    close(g.timerfd); g.timerfd = -1;

    for (int i = 0; i < MAX_MBOX; i++) assert(cx_request("thread/list", NULL, 1000, 100+i) == 0);
    assert(cx_request("thread/list", NULL, 1000, 999) == CX_REQUEST_BUSY);
    mailbox_drain();
    assert(!g.mb_n);
    for (int i = 0; i < MAX_PENDING; i++) { m = read_response(); cJSON_Delete(m); }
    fail_all_pending();
    puts("PASS deferred interrupt, cross-thread notifications, timer/late-response and queue bounds");
}

static void test_attachment_inputs(void)
{
    cJSON *p=cJSON_Parse("{\"threadId\":\"thread-a\",\"text\":\"\",\"attachments\":[{\"name\":\"file.txt\",\"path\":\"/tmp/file.data\",\"imageInput\":false},{\"name\":\"image.png\",\"path\":\"/tmp/image.data\",\"imageInput\":true}]}");
    assert(cx_request("turn/start",p,1000,90)==0);cJSON_Delete(p);mailbox_drain();
    cJSON *m=read_response(),*input=cJSON_GetObjectItem(cJSON_GetObjectItem(m,"params"),"input");
    /* history18: no per-turn delivery block; the file instructions and the language rule travel once as context. */
    assert(cJSON_GetArraySize(input)==4);
    for(int i=0;i<4;i++)assert(!delivery_context_matches(jstr(cJSON_GetArrayItem(input,i),"text")));
    cJSON *contexts=cJSON_GetObjectItem(cJSON_GetObjectItem(m,"params"),"additionalContext");
    const char *files=jstr(cJSON_GetObjectItem(contexts,"gateway.file-delivery"),"value");
    assert(strstr(files,"--file publish <absolute-file-path> --thread thread-a .")&&!strstr(files,DELIVERY_CONTEXT_PREFIX));
    assert(!strcmp(jstr(cJSON_GetObjectItem(contexts,"gateway.file-delivery"),"kind"),"application"));
    assert(strstr(jstr(cJSON_GetObjectItem(contexts,"gateway.response-presentation"),"value"),"a Chinese question gets Chinese"));
    /* Conversations written before history18 keep the old block in history; it stays hidden, with or without the language rule. */
    char legacy[DELIVERY_CONTEXT_MAX];delivery_context(legacy,sizeof(legacy),"thread-a");assert(delivery_context_matches(legacy));
    *strstr(legacy,DELIVERY_LANGUAGE_GUIDE)=0;assert(delivery_context_matches(legacy));
    assert(strstr(jstr(cJSON_GetArrayItem(input,1),"text"),"/tmp/file.data"));
    assert(!strcmp(jstr(cJSON_GetArrayItem(input,2),"type"),"mention"));
    assert(!strcmp(jstr(cJSON_GetArrayItem(input,3),"type"),"localImage"));
    assert(!strcmp(jstr(cJSON_GetArrayItem(input,3),"path"),"/tmp/image.data"));
    char frame[160];
    snprintf(frame,sizeof(frame),"{\"id\":%lld,\"result\":{\"turn\":{\"id\":\"turn-a\"}}}",(long long)jnum(m,"id"));
    cJSON_Delete(m);handle_frame(cJSON_Parse(frame));
    handle_frame(cJSON_Parse("{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thread-a\"}}"));
    puts("PASS file mentions, explicit attachment paths and optional localImage inputs");
}

static void reply(long long id, const char *body)
{
    char frame[1024];
    snprintf(frame, sizeof(frame), "{\"id\":%lld,%s}", id, body);
    handle_frame(cJSON_Parse(frame));
}

static pending_request *pending_turn(void)
{
    for (int i = 0; i < MAX_PENDING; i++)
        if (g.pending[i].used && g.pending[i].op == OP_TURN_START) return &g.pending[i];
    return NULL;
}

static void test_resume(void)
{
    const char *missing = "\"error\":{\"code\":-32600,\"message\":\"thread not found: thread-a\"}";
    for (int scenario = 0; scenario < 7; scenario++) {
        cJSON *params = cJSON_Parse("{\"threadId\":\"thread-a\",\"text\":\"continue 历史\",\"attachments\":[{\"name\":\"file.txt\",\"path\":\"/tmp/file.data\",\"imageInput\":false},{\"name\":\"image.png\",\"path\":\"/tmp/image.data\",\"imageInput\":true}]}");
        g.state = CXS_READY; atomic_store(&g.model_call, 1);
        assert(cx_request("turn/start", params, 3000, 191) == 0);
        mailbox_drain(); cJSON_Delete(params);
        cJSON *initial = read_response();
        long long first_id = (long long)jnum(initial, "id");
        long long deadline = pending_turn()->deadline;
        int completed = completions, errors = turn_errors;
        if (scenario == 5)
            handle_frame(cJSON_Parse("{\"method\":\"turn/started\",\"params\":{\"threadId\":\"thread-a\"}}"));
        reply(first_id, scenario == 6 ? "\"error\":{\"message\":\"thread not found: another-thread\"}" : missing);
        if (scenario < 5) {
            cJSON *resume = read_response(), *rp = cJSON_GetObjectItem(resume, "params");
            long long resume_id = (long long)jnum(resume, "id");
            assert(resume_id != first_id && pending_turn()->deadline == deadline);
            assert(!strcmp(jstr(resume, "method"), "thread/resume"));
            assert(!strcmp(jstr(rp, "threadId"), "thread-a"));
            assert(cJSON_IsTrue(cJSON_GetObjectItem(rp, "excludeTurns")) && cJSON_GetArraySize(rp) == 2);
            assert(completions == completed && turn_errors == errors && atomic_load(&g.model_call) == 1);
            assert(g.state == CXS_TURN_RUNNING);
            reply(first_id, missing); /* Duplicate rejection must not restart recovery. */
            expect_no_response();
            if (scenario == 0) {
                params = cJSON_Parse("{\"threadId\":\"thread-a\",\"text\":\"concurrent\"}");
                assert(cx_request("turn/start", params, 1000, 192) == 0);
                assert(cx_request("thread/delete", params, 1000, 193) == 0);
                mailbox_drain(); cJSON_Delete(params);
                assert(completion_cookie == 193 && completion_status == 409 && completions == completed + 2);
                completed = completions;
                assert(cx_turn_interrupt("thread-a", NULL) == 0); mailbox_drain(); expect_no_response();
            }
            const char *body = scenario == 1 ? "\"error\":{\"message\":\"rollout missing\"}" :
                scenario == 2 ? "\"result\":{}" :
                scenario == 3 ? "\"result\":{\"thread\":{\"id\":\"wrong-thread\"}}" :
                "\"result\":{\"thread\":{\"id\":\"thread-a\",\"turns\":[]}}";
            reply(resume_id, body); cJSON_Delete(resume);
            if (scenario == 0 || scenario == 4) {
                cJSON *retry = read_response();
                long long retry_id = (long long)jnum(retry, "id");
                assert(retry_id != resume_id && retry_id != first_id);
                assert(!strcmp(jstr(retry, "method"), "turn/start"));
                assert(cJSON_Compare(cJSON_GetObjectItem(initial, "params"), cJSON_GetObjectItem(retry, "params"), 1));
                assert(pending_turn()->deadline == deadline && completions == completed && turn_errors == errors);
                reply(resume_id, body); expect_no_response();
                reply(retry_id, scenario == 4 ? missing : "\"result\":{\"turn\":{\"id\":\"continued-turn\"}}");
                cJSON_Delete(retry);
            }
        }
        cJSON_Delete(initial);
        assert(completions == completed + 1 && completion_cookie == 191 && !pending_turn());
        if (scenario == 0) {
            assert(completion_status == 200 && turn_errors == errors);
            cJSON *interrupt = read_response();
            assert(!strcmp(jstr(interrupt, "method"), "turn/interrupt"));
            assert(!strcmp(jstr(cJSON_GetObjectItem(interrupt, "params"), "turnId"), "continued-turn"));
            cJSON_Delete(interrupt);
            handle_frame(cJSON_Parse("{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thread-a\"}}"));
        } else {
            assert(completion_status == 502 && turn_errors == errors + 1);
        }
        if (scenario < 5) assert(atomic_load(&g.model_call) == 1);
        assert(g.state == CXS_READY && !g.interrupt_pending);
        for (int i = 0; i < MAX_PENDING; i++) assert(!g.pending[i].turn_params);
        expect_no_response();
    }
    puts("PASS bounded thread recovery, original context/attachments/deadline, stale IDs, failures and deferred stop");
}

static void test_resume_expiry(void)
{
    cJSON *p = cJSON_Parse("{\"threadId\":\"thread-a\",\"text\":\"expiry\"}");
    assert(cx_request("turn/start", p, 1000, 194) == 0); cJSON_Delete(p); mailbox_drain();
    cJSON *m = read_response();
    reply((long long)jnum(m,"id"), "\"error\":{\"message\":\"thread not found: thread-a\"}"); cJSON_Delete(m);
    m = read_response();
    pending_turn()->deadline = now_ms() - 1;
    int completed = completions;
    reply((long long)jnum(m,"id"), "\"result\":{\"thread\":{\"id\":\"thread-a\"}}"); cJSON_Delete(m);
    assert(g.state == CXS_DEAD && g.wfd == -1 && !g.tx_head && !pending_turn());
    assert(completion_cookie == 194 && completion_status == 504 && completions == completed + 1);
    for (int i = 0; i < MAX_PENDING; i++) assert(!g.pending[i].turn_params);
    puts("PASS expired resume cannot submit a late turn; retained payload released");
}

static void test_plugin_context(void)
{
    char text[GW_DEVELOPER_INSTRUCTIONS_MAX + 2];
    const size_t sizes[] = {2047, 2048, 2293, GW_DEVELOPER_INSTRUCTIONS_MAX};
    for (size_t n = 0; n < sizeof(sizes)/sizeof(sizes[0]); n++) {
        size_t bytes=sizes[n], i=0;
        for (;i+3<=bytes;i+=3)memcpy(text+i,"\xe7\xbd\x91",3);
        for (;i<bytes;i++)text[i]='x';
        text[bytes]='\0';
        cJSON *p=cJSON_CreateObject();
        cJSON_AddStringToObject(p,"cwd","/private/plugin-task");
        cJSON_AddStringToObject(p,"developerInstructions",text);
        assert(cx_request("thread/start",p,1000,195)==0);
        cJSON_Delete(p);memset(text,0,sizeof(text));mailbox_drain();
        cJSON *request=read_response(),*params=cJSON_GetObjectItem(request,"params");
        const char *sent=jstr(params,"developerInstructions");
        assert(!strcmp(jstr(params,"cwd"),"/private/plugin-task") && strlen(sent)==bytes);
        for(i=0;i+3<=bytes;i+=3)assert(!memcmp(sent+i,"\xe7\xbd\x91",3));
        for(;i<bytes;i++)assert(sent[i]=='x');
        reply((long long)jnum(request,"id"),"\"result\":{\"thread\":{\"id\":\"plugin-thread\"}}");
        cJSON_Delete(request);assert(completion_status==200&&completion_cookie==195);
    }
    memset(text,'x',sizeof(text)-1);text[sizeof(text)-1]=0;
    cJSON *p=cJSON_CreateObject();cJSON_AddStringToObject(p,"developerInstructions",text);
    assert(cx_request("thread/start",p,1000,195)==CX_REQUEST_TOO_LARGE);
    assert(!g.mb_n);expect_no_response();cJSON_Delete(p);
    assert(cx_request("unsupported",NULL,1000,195)==CX_REQUEST_INVALID);
    atomic_store(&g.maintenance,CX_DRAIN);
    assert(cx_request("thread/start",NULL,1000,195)==CX_REQUEST_UNAVAILABLE);
    atomic_store(&g.maintenance,CX_NORMAL);
    assert(!g.mb_n);expect_no_response();
    puts("PASS complete UTF-8 plugin context across 2048-byte boundary and through shared 4096-byte limit; overflow, invalid and unavailable remain distinct");
}

static void feed_codex_pipe(int fd, const char *line)
{
    size_t length = strlen(line);
    for (size_t pos = 0; pos < length;) {
        size_t bytes = length - pos > 383 ? 383 : length - pos;
        assert(write(fd, line + pos, bytes) == (ssize_t)bytes);
        pos += bytes;
        read_and_dispatch();
        assert(g.rfd >= 0 && g.wfd >= 0);
    }
}

static void test_large_frames(void)
{
    int input[2];
    assert(pipe2(input, O_NONBLOCK | O_CLOEXEC) == 0);
    g.rfd = input[0]; g.state = CXS_READY;
    char *bulk = malloc(FRAME_MAX + 17), *line;
    assert(bulk); memset(bulk, 'x', FRAME_MAX + 16); bulk[FRAME_MAX + 16] = 0;

    g.pending[0] = (pending_request){.id=511,.cookie=501,.op=OP_THREAD_ITEMS,.used=1};
    assert(asprintf(&line, "{\"result\":{\"data\":[{\"item\":{\"aggregatedOutput\":\"%s\","
        "\"id\":\"tool\",\"type\":\"commandExecution\"}}],\"nextCursor\":\"older\"},\"id\":511}\n", bulk)>0);
    feed_codex_pipe(input[1], line); free(line);
    assert(completion_cookie == 501 && completion_status == 200 && strstr(completion, "outputTruncated") &&
           strstr(completion, "older") && !strstr(completion, "aggregatedOutput"));

    assert(asprintf(&line, "{\"params\":{\"permissions\":{\"scope\":\"%s\"}},"
        "\"method\":\"item/permissions/requestApproval\",\"id\":3000}\n", bulk)>0);
    feed_codex_pipe(input[1], line); free(line);
    cJSON *reply = read_response();
    assert(jnum(reply,"id")==3000 && !appr_find(3000));
    cJSON *permissions = cJSON_GetObjectItem(cJSON_GetObjectItem(reply,"result"),"permissions");
    assert(cJSON_IsObject(permissions) && !permissions->child);
    cJSON_Delete(reply);

    g.pending[0] = (pending_request){.id=512,.cookie=502,.op=OP_THREAD_LIST,.used=1};
    assert(asprintf(&line, "{\"result\":{\"private\":\"%s\"},\"id\":512}\n", bulk)>0);
    feed_codex_pipe(input[1], line); free(line);
    assert(completion_cookie==502 && completion_status==502 && !g.pending[0].used);
    expect_no_response();

    /* Whitespace counts on the wire. A frame exactly at the limit and one byte
     * beyond it both retain the following newline and the next RPC record. */
    for (size_t n=FRAME_MAX; n<=FRAME_MAX+1; n++) {
        const char *m="{\"method\":\"thread/status/changed\"}";
        memset(bulk,' ',n); memcpy(bulk,m,strlen(m)); bulk[n]='\n'; bulk[n+1]=0;
        feed_codex_pipe(input[1],bulk);
        assert(!strcmp(last_event,"thread_status") && !oversized.active && !g.rlen);
    }
    free(bulk);
    close(input[1]); close(input[0]); g.rfd=-1;
    puts("PASS large history retains its cursor, oversized permissions are denied, RPC errors stay local, and exact wire limits resynchronize");
}

static void exercise_tool_output(int fd, const char *quoted, size_t expected)
{
    char *line = NULL;
    st_set(g.cur_thread, sizeof(g.cur_thread), "thread-nul");
    set_turn_id("turn-nul");
    g.state = CXS_TURN_RUNNING;
    assert(asprintf(&line,
        "{\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"threadId\":\"thread-nul\","
        "\"turnId\":\"turn-nul\",\"itemId\":\"cmd-nul\",\"delta\":%s}}\n", quoted) > 0);
    feed_codex_pipe(fd, line); free(line);
    cJSON *delta = cJSON_Parse(last_tool_delta);
    assert(delta && visible_nulls(delta, "delta") == expected);
    cJSON_Delete(delta);

    assert(asprintf(&line,
        "{\"method\":\"item/completed\",\"params\":{\"threadId\":\"thread-nul\",\"turnId\":\"turn-nul\","
        "\"item\":{\"id\":\"cmd-nul\",\"type\":\"commandExecution\",\"aggregatedOutput\":%s}}}\n", quoted) > 0);
    feed_codex_pipe(fd, line); free(line);
    cJSON *completed = cJSON_Parse(last_completed_item);
    assert(completed && command_item_nulls(cJSON_GetObjectItem(completed, "item")) == expected);
    cJSON_Delete(completed);

    assert(!g.pending[0].used);
    g.pending[0] = (pending_request){.id = 951, .cookie = 952, .op = OP_THREAD_ITEMS, .used = 1};
    assert(asprintf(&line,
        "{\"id\":951,\"result\":{\"data\":[{\"turnId\":\"turn-nul\",\"item\":{"
        "\"id\":\"cmd-nul\",\"type\":\"commandExecution\",\"aggregatedOutput\":%s}}]}}\n", quoted) > 0);
    feed_codex_pipe(fd, line); free(line);
    cJSON *history = cJSON_Parse(completion);
    assert(completion_cookie == 952 && completion_status == 200 && history);
    assert(command_items_nulls(cJSON_GetObjectItem(history, "data")) == expected);
    cJSON_Delete(history);

    feed_codex_pipe(fd, "{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thread-nul\","
        "\"turn\":{\"id\":\"turn-nul\",\"status\":\"completed\"}}}\n");
    assert(g.state == CXS_READY && !strcmp(last_event, "turn_completed") && !g.rlen);
}

static void test_tool_output_nulls(void)
{
    int input[2];
    assert(pipe2(input, O_NONBLOCK | O_CLOEXEC) == 0);
    g.rfd = input[0];
    exercise_tool_output(input[1], "\"工具输出\\u0000literal \\\\u0000 \\u2400 \\u2401\"", 2);
    cJSON *delta = cJSON_Parse(last_tool_delta);
    assert(!strcmp(jstr(delta, "delta"), "工具输出␀literal \\u0000 ␀ ␁"));
    cJSON_Delete(delta);

    const char *fixture = getenv("GW_TEST_CODEX_TOOL_OUTPUTS");
    if (fixture) {
        FILE *file = fopen(fixture, "r");
        assert(file);
        char *encoded = NULL;
        size_t capacity = 0, cases = 0;
        while (getline(&encoded, &capacity, file) != -1) {
            char *quoted;
            unsigned long count = strtoul(encoded, &quoted, 10);
            assert(count && quoted[0] == ' ' && quoted[1] == '"');
            encoded[strcspn(encoded, "\r\n")] = 0;
            exercise_tool_output(input[1], quoted + 1, (size_t)count);
            cases++;
        }
        assert(cases == 2 && !ferror(file));
        free(encoded);
        fclose(file);
        puts("PASS both archived binary outputs keep live delivery, history and turn completion on the same pipe");
    }
    close(input[1]); close(input[0]); g.rfd = -1;
    puts("PASS tool output NUL is visible and literal escape text stays intact");

    const char *reject[] = {
        "{\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"delta\":\"␀\",\"threadId\":\"thread\\u0000\"}}",
        "{\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"delta\":\"x\\u0000\",\"itemId\\u0000\":\"x\"}}",
        "{\"ID\":7,\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"delta\":\"x\\u0000\"}}",
        "{\"id\":7,\"method\":\"item/commandExecution/requestApproval\",\"params\":{\"command\":\"x\\u0000\"}}",
        "{\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"aggregatedOutput\":\"x\\u0000\"}}}",
        "{\"id\":953,\"result\":{\"data\":[{\"type\":\"commandExecution\",\"aggregatedOutput\":\"x\\u0000\"}]}}",
        "{\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"delta\":\"x\\u0000\"}} trailing"
    };
    for (size_t i = 0; i < sizeof(reject) / sizeof(reject[0]); i++) {
        const char *kind, *reason;
        assert(!parse_codex_frame(reject[i], strlen(reject[i]), &kind, &reason));
    }
    const char strict[] = "{\"delta\":\"x\\u0000\"}";
    assert(!gw_json_parse(strict, sizeof(strict) - 1));
    puts("PASS NUL in control fields, keys or unrelated RPCs and malformed frames stay rejected");
}

int main(void)
{
    g.started = 1;
    int fds[2];
    assert(pipe(fds) == 0);
    response_fd = fds[0];
    g.wfd = fds[1];
    fcntl(g.wfd, F_SETFL, O_NONBLOCK);
    g.rfd = -1; g.pid = -1;
    g.wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    g.state = CXS_READY;
    g.next_id = 100;
    g.pending_turn_id = -1;
    test_approvals();
    test_permission_approvals();
    test_turn(3999, 0);
    test_turn(4000, 0);
    test_turn(GW_TEXT_MAX, 0);
    test_turn(40, 1);
    test_attachment_inputs();
    test_resume();
    test_async_edges();
    char over[GW_TEXT_MAX + 2];
    memset(over, 'x', sizeof(over) - 1); over[sizeof(over) - 1] = '\0';
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "text", over);
    assert(cx_request("turn/start", p, 1, 77) == CX_REQUEST_TOO_LARGE);
    expect_no_response();
    cJSON_Delete(p);
    puts("PASS UTF-8 messages through 16000 bytes, overflow rejection and RPC errors");
    test_plugin_context();
    test_large_frames();
    test_tool_output_nulls();
    test_resume_expiry();
    free(last_payload);
    free(last_tool_delta);
    free(last_completed_item);
    free(completion);
    pthread_mutex_lock(&mailbox_lock);
    g.started = 0;
    pthread_mutex_unlock(&mailbox_lock);
    char thread[80], turn[80];
    assert(!cx_cards_context(thread, sizeof(thread), turn, sizeof(turn), NULL, 0));
    assert(!thread[0] && !turn[0] && cx_restart() == -1);
    assert(cx_set_maintenance(CX_NORMAL) == -1);
    puts("PASS late card and restart callbacks after connector shutdown");
    close(g.wakefd);
    close(fds[0]);
    return 0;
}
