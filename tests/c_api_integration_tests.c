#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc_warden/alloc_warden.h"

#define CHECK(expr)                                                    \
    do {                                                               \
        if (!(expr)) {                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
            exit(1);                                                   \
        }                                                              \
    } while (0)

_Static_assert(sizeof(aw_task_status) == 4, "task status ABI");
_Static_assert(sizeof(aw_task_result) == 12, "task result ABI");
_Static_assert(sizeof(aw_scheduler_options) == 8, "scheduler options ABI");
_Static_assert(sizeof(aw_scheduler_options_ex) == 16, "scheduler options_ex ABI");
_Static_assert(sizeof(aw_optional_bytes) == 16, "optional bytes ABI");
_Static_assert(sizeof(aw_calibration_result) == 64, "calibration result ABI");
_Static_assert(sizeof(aw_pressure_result) == 160, "pressure result ABI");
_Static_assert(sizeof(aw_pressure_controller_options) == 32, "pressure controller options ABI");
_Static_assert(sizeof(aw_manager_stats) == 88, "manager stats ABI");
_Static_assert(sizeof(aw_scheduler_stats) == 104, "scheduler stats ABI");

typedef struct fixture {
    unsigned loads, destroys, calls;
} fixture;
static void* load(void* context) {
    fixture* f = context;
    ++f->loads;
    return f;
}
static void destroy(void* context, void* resource) {
    fixture* f = context;
    CHECK(resource == context);
    ++f->destroys;
}
static aw_status work(void* context, void* resource, const aw_stop_token* stop) {
    fixture* f = context;
    uint32_t requested = 99;
    CHECK(resource == context);
    CHECK(aw_stop_requested(stop, &requested) == AW_OK);
    CHECK(requested == 0);
    ++f->calls;
    return AW_OK;
}
static aw_status fail(void* context, void* resource, const aw_stop_token* stop) {
    (void)context;
    (void)resource;
    (void)stop;
    return AW_INVALID_ARGUMENT;
}
static aw_manager* make_manager(fixture* f) {
    aw_manager* m = NULL;
    CHECK(aw_manager_create(100, AW_EVICTION_LRU, &m) == AW_OK);
    aw_resource_spec spec = {"model", {40, 20, 10}, load, destroy, f};
    CHECK(aw_manager_register(m, &spec) == AW_OK);
    return m;
}
static aw_scheduler* make_scheduler(aw_manager* m) {
    aw_scheduler* s = NULL;
    CHECK(aw_scheduler_create(m, NULL, &s) == AW_OK);
    return s;
}
static aw_task* submit(aw_scheduler* s, const char* id, aw_task_fn callback, fixture* f) {
    aw_task* t = NULL;
    CHECK(aw_scheduler_submit(s, id, AW_PRIORITY_NORMAL, callback, f, &t) == AW_OK);
    CHECK(t != NULL);
    return t;
}
static aw_task_result wait_result(aw_task* t) {
    aw_task_result result;
    CHECK(aw_task_wait(t, 5000, &result) == AW_OK);
    return result;
}
static void scheduler(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);
    aw_task* t = submit(s, "model", work, &f);
    aw_task_result result = wait_result(t);
    CHECK(result.status == AW_TASK_COMPLETED && result.acquire_status == AW_OK &&
          result.callback_status == AW_OK);
    CHECK(f.calls == 1 && f.loads == 1);
    aw_memory_snapshot memory;
    CHECK(aw_manager_get_memory(m, &memory) == AW_OK && memory.reserved == 40);
    uint32_t accepted = 1;
    CHECK(aw_task_cancel(t, &accepted) == AW_OK && accepted == 0);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    CHECK(f.destroys == 1);
}
static void errors(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);
    aw_task* t = submit(s, "unknown", work, &f);
    aw_task_result result = wait_result(t);
    CHECK(result.status == AW_TASK_RESOURCE_UNAVAILABLE &&
          result.acquire_status == AW_UNKNOWN_RESOURCE);
    aw_task_destroy(t);
    t = submit(s, "model", fail, &f);
    result = wait_result(t);
    CHECK(result.status == AW_TASK_FAILED && result.callback_status == AW_INVALID_ARGUMENT);
    aw_task_destroy(t);
    CHECK(aw_scheduler_request_stop(s) == AW_OK);
    t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_STOPPED);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
}
static void lifetime(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);
    aw_manager_destroy(m);
    aw_task* t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_scheduler_destroy(s);
    CHECK(f.destroys == 1);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);
}
static void admission(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_admission_snapshot a, b;
    CHECK(aw_manager_get_admission(m, &a) == AW_OK && !a.remaining.present);
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){0, 1, 0}, &b) == AW_OK);
    CHECK(b.remaining.present && b.remaining.value == 0 && b.remaining.reserved == 0);
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){100, 1, 0}, &a) ==
          AW_BUSY);
    aw_scheduler* s = make_scheduler(m);
    aw_task* t = submit(s, "model", work, &f);
    aw_task_result r = wait_result(t);
    CHECK(r.status == AW_TASK_RESOURCE_UNAVAILABLE && r.acquire_status == AW_MEMORY_PRESSURE);
    aw_task_destroy(t);
    CHECK(aw_manager_get_admission(m, &a) == AW_OK);
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){0, 0, 0}, &b) == AW_OK);
    CHECK(!b.remaining.present);
    t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
}
static void probe(void) {
    aw_memory_probe* p = NULL;
    aw_status status = aw_memory_probe_create(&p);
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__) || defined(_WIN32)
    CHECK(status == AW_OK && p);
#else
    if (status == AW_UNSUPPORTED) {
        CHECK(!p);
        return;
    }
    CHECK(status == AW_OK && p);
#endif
    aw_memory_observation o;
    CHECK(aw_memory_probe_sample(p, AW_MEMORY_BASIC, &o) == AW_OK);
    CHECK(o.sampled_at_ns != 0 && o.detail == AW_MEMORY_BASIC);
    CHECK(aw_memory_probe_sample(p, AW_MEMORY_DETAILED, &o) == AW_OK);
    CHECK(o.sampled_at_ns != 0 && o.detail == AW_MEMORY_DETAILED);
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_pressure_options options = {UINT64_MAX, 0, 5000, 1};
    aw_pressure_result r;
    CHECK(aw_manager_refresh_pressure(m, p, &options, &r) == AW_OK);
    CHECK(r.applied && r.admission.remaining.present && r.admission.remaining.value == 0);
    CHECK(r.pressure == AW_PRESSURE_CRITICAL || r.pressure == AW_PRESSURE_UNKNOWN);
    aw_manager_destroy(m);
    aw_memory_probe_destroy(p);
}
static aw_memory_observation observation(int64_t at, uint64_t pss) {
    aw_memory_observation o = {0};
    o.sampled_at_ns = at;
    o.proportional = (aw_optional_bytes){pss, 1, 0};
    return o;
}
static aw_memory_observation rss_observation(int64_t at, uint64_t rss, aw_resident_source source) {
    aw_memory_observation o = {0};
    o.sampled_at_ns = at;
    o.resident = (aw_optional_bytes){rss, 1, 0};
    o.resident_source = source;
    return o;
}
static void calibration(void) {
    aw_memory_observation load_samples[] = {observation(2, 190)};
    aw_memory_observation work_samples[] = {observation(4, 180)};
    aw_calibration_run run = {observation(1, 20),  load_samples, 1,
                              observation(3, 160), work_samples, 1};
    aw_calibration_result r;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &r) == AW_OK);
    CHECK(r.error == AW_CALIBRATION_OK && r.has_observed && r.has_recommended);
    CHECK(r.observed.resident == 140 && r.observed.initialization_extra == 30 &&
          r.observed.working_extra == 20);
    CHECK(r.recommended.resident == 168 && r.recommended.initialization_extra == 36 &&
          r.recommended.working_extra == 24);
    /* Windows RSS source must be accepted consistently for RSS calibration. */
    CHECK(AW_RESIDENT_WINDOWS_PROCESS_MEMORY == 4);
    aw_memory_observation win_load[] = {
        rss_observation(2, 190, AW_RESIDENT_WINDOWS_PROCESS_MEMORY)};
    aw_memory_observation win_work[] = {
        rss_observation(4, 180, AW_RESIDENT_WINDOWS_PROCESS_MEMORY)};
    aw_calibration_run win_run = {
        rss_observation(1, 20, AW_RESIDENT_WINDOWS_PROCESS_MEMORY),  win_load, 1,
        rss_observation(3, 160, AW_RESIDENT_WINDOWS_PROCESS_MEMORY), win_work, 1};
    aw_calibration_options rss_opts = {AW_CALIBRATION_RSS, 0};
    CHECK(aw_calibrate_memory(&win_run, (aw_memory_estimate){0}, &rss_opts, &r) == AW_OK);
    CHECK(r.error == AW_CALIBRATION_OK && r.has_recommended);
    CHECK(r.recommended.resident == 140 && r.recommended.initialization_extra == 30 &&
          r.recommended.working_extra == 20);
    work_samples[0].sampled_at_ns = 2;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &r) == AW_OK);
    CHECK(r.error == AW_CALIBRATION_INVALID_CHRONOLOGY && !r.has_recommended);
    /* ABI-03: negative timestamps must be rejected as invalid chronology. */
    aw_memory_observation neg_load[] = {observation(-50, 190)};
    aw_memory_observation neg_work[] = {observation(-10, 180)};
    aw_calibration_run neg_run = {observation(-100, 20), neg_load, 1,
                                  observation(-20, 160), neg_work, 1};
    CHECK(aw_calibrate_memory(&neg_run, (aw_memory_estimate){0}, NULL, &r) == AW_OK);
    CHECK(r.error == AW_CALIBRATION_INVALID_CHRONOLOGY && !r.has_recommended);
    work_samples[0] = observation(4, UINT64_MAX);
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &r) == AW_OK);
    CHECK(r.error == AW_CALIBRATION_OVERFLOW && r.has_observed && !r.has_recommended);
}
static void estimate(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    CHECK(aw_manager_raise_estimate(m, "model", (aw_memory_estimate){50, 5, 15}) == AW_OK);
    aw_memory_estimate e;
    CHECK(aw_manager_get_estimate(m, "model", &e) == AW_OK);
    CHECK(e.resident == 50 && e.initialization_extra == 20 && e.working_extra == 15);
    aw_lease* lease = NULL;
    CHECK(aw_manager_acquire(m, "model", &lease) == AW_OK);
    CHECK(aw_manager_raise_estimate(m, "model", (aw_memory_estimate){60, 0, 0}) == AW_BUSY);
    aw_lease_destroy(lease);
    CHECK(aw_manager_unload(m, "model") == AW_OK);
    CHECK(aw_manager_raise_estimate(m, "model", (aw_memory_estimate){UINT64_MAX, 0, 0}) ==
          AW_ESTIMATE_REJECTED);
    CHECK(aw_manager_raise_estimate(m, "other", (aw_memory_estimate){0}) == AW_UNKNOWN_RESOURCE);
    /* Bidirectional set_estimate: lower, raise, busy, overflow, invalid args. */
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){15, 5, 5}) == AW_OK);
    CHECK(aw_manager_get_estimate(m, "model", &e) == AW_OK);
    CHECK(e.resident == 15 && e.initialization_extra == 5 && e.working_extra == 5);
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){UINT64_MAX, 1, 0}) ==
          AW_ESTIMATE_REJECTED);
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){UINT64_MAX, 0, 1}) ==
          AW_ESTIMATE_REJECTED);
    CHECK(aw_manager_set_estimate(m, "other", (aw_memory_estimate){0}) == AW_UNKNOWN_RESOURCE);
    CHECK(aw_manager_set_estimate(NULL, "model", (aw_memory_estimate){0}) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_estimate(m, "", (aw_memory_estimate){0}) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_acquire(m, "model", &lease) == AW_OK);
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){10, 0, 0}) == AW_BUSY);
    aw_lease_destroy(lease);
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){10, 0, 0}) == AW_BUSY);
    CHECK(aw_manager_unload(m, "model") == AW_OK);
    CHECK(aw_manager_set_estimate(m, "model", (aw_memory_estimate){30, 10, 5}) == AW_OK);
    CHECK(aw_manager_get_estimate(m, "model", &e) == AW_OK);
    CHECK(e.resident == 30 && e.initialization_extra == 10 && e.working_extra == 5);
    aw_manager_destroy(m);
}
static void unregister_integration(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);
    aw_task* t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);
    CHECK(aw_manager_unregister(m, "model") == AW_BUSY);
    CHECK(aw_manager_unload(m, "model") == AW_OK);
    CHECK(aw_manager_unregister(m, "model") == AW_OK);
    t = submit(s, "model", work, &f);
    aw_task_result r = wait_result(t);
    CHECK(r.status == AW_TASK_RESOURCE_UNAVAILABLE && r.acquire_status == AW_UNKNOWN_RESOURCE);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    CHECK(f.loads == 1 && f.destroys == 1 && f.calls == 1);
}
static void invalid(void) {
    aw_scheduler* s = NULL;
    CHECK(aw_scheduler_create(NULL, NULL, &s) == AW_INVALID_ARGUMENT && !s);
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler_options options = {0, 1};
    CHECK(aw_scheduler_create(m, &options, &s) == AW_INVALID_ARGUMENT && !s);
    CHECK(aw_scheduler_create_ex(NULL, NULL, &s) == AW_INVALID_ARGUMENT && !s);
    CHECK(aw_scheduler_create_ex(m, NULL, NULL) == AW_INVALID_ARGUMENT);
    aw_scheduler_options_ex bad_ex = {0, 1, 10};
    CHECK(aw_scheduler_create_ex(m, &bad_ex, &s) == AW_INVALID_ARGUMENT && !s);
    bad_ex = (aw_scheduler_options_ex){1, 0, 10};
    CHECK(aw_scheduler_create_ex(m, &bad_ex, &s) == AW_INVALID_ARGUMENT && !s);
    bad_ex = (aw_scheduler_options_ex){1, 1, UINT64_MAX};
    CHECK(aw_scheduler_create_ex(m, &bad_ex, &s) == AW_INVALID_ARGUMENT && !s);
    s = make_scheduler(m);
    aw_task* t = NULL;
    CHECK(aw_scheduler_submit(s, "model", 99, work, &f, &t) == AW_INVALID_ARGUMENT && !t);
    aw_task_result r = {AW_TASK_FAILED, 99, 99};
    CHECK(aw_task_wait(NULL, 0, &r) == AW_INVALID_ARGUMENT && r.callback_status == 0);
    aw_admission_snapshot a;
    CHECK(aw_manager_update_admission(m, 0, (aw_optional_bytes){1, 2, 0}, &a) ==
          AW_INVALID_ARGUMENT);
    /* ABI-01: non-zero reserved field in aw_optional_bytes must be rejected. */
    CHECK(aw_manager_update_admission(m, 0, (aw_optional_bytes){1, 1, 1}, &a) ==
          AW_INVALID_ARGUMENT);
    aw_calibration_run run = {0};
    run.loading_count = 1;
    aw_calibration_result cr;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &cr) == AW_INVALID_ARGUMENT);
    /* MED-03: malformed baseline/resident must return AW_INVALID_ARGUMENT even with 0 counts. */
    run.loading_count = 0;
    run.baseline.resident.present = 99;
    run.baseline.resident_source = 999;
    run.resident.detail = 999;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &cr) == AW_INVALID_ARGUMENT);
    aw_calibration_run bad_source = {0};
    bad_source.baseline.resident_source = AW_RESIDENT_WINDOWS_PROCESS_MEMORY + 1;
    CHECK(aw_calibrate_memory(&bad_source, (aw_memory_estimate){0}, NULL, &cr) ==
          AW_INVALID_ARGUMENT);
    aw_calibration_run bad_res = {0};
    bad_res.baseline.resident.reserved = 1;
    CHECK(aw_calibrate_memory(&bad_res, (aw_memory_estimate){0}, NULL, &cr) == AW_INVALID_ARGUMENT);
    aw_stop_callback* sc = NULL;
    CHECK(aw_stop_callback_register(NULL, NULL, NULL, &sc) == AW_INVALID_ARGUMENT && !sc);
    aw_stop_callback_destroy(NULL);
    aw_manager_stats ms = {0};
    ms.acquire_hits = 1;
    CHECK(aw_manager_get_stats(NULL, &ms) == AW_INVALID_ARGUMENT && ms.acquire_hits == 0);
    CHECK(aw_manager_get_stats(m, NULL) == AW_INVALID_ARGUMENT);
    aw_scheduler_stats ss = {0};
    ss.submitted = 1;
    CHECK(aw_scheduler_get_stats(NULL, &ss) == AW_INVALID_ARGUMENT && ss.submitted == 0);
    CHECK(aw_scheduler_get_stats(s, NULL) == AW_INVALID_ARGUMENT);
    aw_pressure_controller* pc = NULL;
    aw_pressure_controller_options bad_pc_opts = {0, 0, 0, 0, 0};
    CHECK(aw_pressure_controller_create(&bad_pc_opts, &pc) == AW_INVALID_ARGUMENT && !pc);
    bad_pc_opts.max_sample_age_ms = 1000;
    bad_pc_opts.trim_on_critical = 2;
    CHECK(aw_pressure_controller_create(&bad_pc_opts, &pc) == AW_INVALID_ARGUMENT && !pc);
    CHECK(aw_pressure_controller_create(NULL, NULL) == AW_INVALID_ARGUMENT);
    aw_memory_pressure lp = AW_PRESSURE_CRITICAL;
    CHECK(aw_pressure_controller_last_pressure(NULL, &lp) == AW_INVALID_ARGUMENT &&
          lp == AW_PRESSURE_UNKNOWN);
    CHECK(aw_pressure_controller_create(NULL, &pc) == AW_OK && pc != NULL);
    CHECK(aw_pressure_controller_last_pressure(pc, NULL) == AW_INVALID_ARGUMENT);
    aw_pressure_result pr = {0};
    pr.pressure = AW_PRESSURE_CRITICAL;
    pr.applied = 1;
    CHECK(aw_pressure_controller_refresh(NULL, m, NULL, &pr) == AW_INVALID_ARGUMENT &&
          pr.pressure == AW_PRESSURE_UNKNOWN && pr.applied == 0);
    pr.pressure = AW_PRESSURE_CRITICAL;
    CHECK(aw_pressure_controller_refresh(pc, m, NULL, &pr) == AW_INVALID_ARGUMENT &&
          pr.pressure == AW_PRESSURE_UNKNOWN);
    CHECK(aw_pressure_controller_refresh(pc, m, NULL, NULL) == AW_INVALID_ARGUMENT);
    aw_memory_probe* probe_for_invalid = NULL;
    if (aw_memory_probe_create(&probe_for_invalid) == AW_OK && probe_for_invalid != NULL) {
        pr.pressure = AW_PRESSURE_CRITICAL;
        CHECK(aw_pressure_controller_refresh(pc, NULL, probe_for_invalid, &pr) ==
                  AW_INVALID_ARGUMENT &&
              pr.pressure == AW_PRESSURE_UNKNOWN);
        CHECK(aw_pressure_controller_refresh(pc, m, probe_for_invalid, NULL) ==
              AW_INVALID_ARGUMENT);
        aw_memory_probe_destroy(probe_for_invalid);
    }
    aw_pressure_controller_destroy(pc);
    aw_pressure_controller_destroy(NULL);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    aw_task_destroy(NULL);
    aw_scheduler_destroy(NULL);
    aw_memory_probe_destroy(NULL);
}

typedef struct ex_ctx {
    unsigned executed;
    unsigned completed;
    unsigned destroyed;
    aw_task_result last_result;
    int fail;
} ex_ctx;
static aw_status ex_work(void* context, void* resource, const aw_stop_token* stop) {
    ex_ctx* ctx = context;
    uint32_t requested = 0;
    CHECK(resource != NULL);
    CHECK(aw_stop_requested(stop, &requested) == AW_OK);
    ++ctx->executed;
    return ctx->fail ? AW_INVALID_ARGUMENT : AW_OK;
}
static void ex_complete(void* context, const aw_task_result* result) {
    ex_ctx* ctx = context;
    CHECK(ctx->destroyed == 0);
    CHECK(result != NULL);
    ctx->last_result = *result;
    ++ctx->completed;
}
static void ex_destroy(void* context) {
    ex_ctx* ctx = context;
    ++ctx->destroyed;
}
static void submit_ex(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler_options opts = {1, 2};
    aw_scheduler* s = NULL;
    CHECK(aw_scheduler_create(m, &opts, &s) == AW_OK);

    /* Invalid submission must invoke neither on_complete nor context_destroy. */
    ex_ctx invalid_ctx = {0};
    aw_task* t = NULL;
    CHECK(aw_scheduler_submit_ex(s, "", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &invalid_ctx, &t) == AW_INVALID_ARGUMENT);
    CHECK(t == NULL && invalid_ctx.executed == 0 && invalid_ctx.completed == 0 &&
          invalid_ctx.destroyed == 0);

    /* Completed task: on_complete runs before context_destroy and before wait returns. */
    ex_ctx ok_ctx = {0};
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &ok_ctx, &t) == AW_OK);
    aw_task_result r = wait_result(t);
    CHECK(r.status == AW_TASK_COMPLETED && ok_ctx.executed == 1 && ok_ctx.completed == 1 &&
          ok_ctx.destroyed == 1 && ok_ctx.last_result.status == AW_TASK_COMPLETED);
    aw_task_destroy(t);

    /* Failed task preserves callback_status in on_complete and destroys context. */
    ex_ctx fail_ctx = {0};
    fail_ctx.fail = 1;
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &fail_ctx, &t) == AW_OK);
    r = wait_result(t);
    CHECK(r.status == AW_TASK_FAILED && r.callback_status == AW_INVALID_ARGUMENT);
    CHECK(fail_ctx.completed == 1 && fail_ctx.destroyed == 1 &&
          fail_ctx.last_result.status == AW_TASK_FAILED &&
          fail_ctx.last_result.callback_status == AW_INVALID_ARGUMENT);
    aw_task_destroy(t);

    /* Fire-and-forget on UnknownResource: destroy handle early, still invokes complete+destroy. */
    ex_ctx missing_ctx = {0};
    CHECK(aw_scheduler_submit_ex(s, "unknown", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &missing_ctx, &t) == AW_OK);
    aw_task_destroy(t);

    /* Single worker + FIFO: waiting on a fence task ensures missing_ctx finished before stop. */
    ex_ctx fence_ctx = {0};
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &fence_ctx, &t) == AW_OK);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    CHECK(fence_ctx.completed == 1 && fence_ctx.destroyed == 1);
    aw_task_destroy(t);

    /* Stopped submission synchronously invokes on_complete and context_destroy. */
    CHECK(aw_scheduler_request_stop(s) == AW_OK);
    ex_ctx stopped_ctx = {0};
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_NORMAL, ex_work, ex_complete, ex_destroy,
                                 &stopped_ctx, &t) == AW_OK);
    CHECK(wait_result(t).status == AW_TASK_STOPPED);
    CHECK(stopped_ctx.completed == 1 && stopped_ctx.destroyed == 1 &&
          stopped_ctx.last_result.status == AW_TASK_STOPPED);
    aw_task_destroy(t);

    aw_scheduler_destroy(s);
    CHECK(missing_ctx.executed == 0 && missing_ctx.completed == 1 && missing_ctx.destroyed == 1 &&
          missing_ctx.last_result.status == AW_TASK_RESOURCE_UNAVAILABLE &&
          missing_ctx.last_result.acquire_status == AW_UNKNOWN_RESOURCE);
    aw_manager_destroy(m);
}

typedef struct stop_cb_ctx {
    unsigned fired;
} stop_cb_ctx;
static void on_stop_fired(void* context) {
    stop_cb_ctx* ctx = context;
    ++ctx->fired;
}
static aw_status stop_cb_work(void* context, void* resource, const aw_stop_token* stop) {
    stop_cb_ctx* ctx = context;
    (void)resource;
    aw_stop_callback* cb = NULL;
    CHECK(aw_stop_callback_register(stop, on_stop_fired, ctx, &cb) == AW_OK && cb != NULL);
    aw_stop_callback_destroy(cb);
    return AW_OK;
}
static void stop_callback(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);
    stop_cb_ctx ctx = {0};
    aw_task* t = NULL;
    CHECK(aw_scheduler_submit(s, "model", AW_PRIORITY_NORMAL, stop_cb_work, &ctx, &t) == AW_OK);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    CHECK(ctx.fired == 0);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
}

static void stats(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = make_scheduler(m);

    aw_task* t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);

    t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);

    t = submit(s, "unknown", work, &f);
    CHECK(wait_result(t).status == AW_TASK_RESOURCE_UNAVAILABLE);
    aw_task_destroy(t);

    t = submit(s, "model", fail, &f);
    CHECK(wait_result(t).status == AW_TASK_FAILED);
    aw_task_destroy(t);

    CHECK(aw_manager_unload(m, "model") == AW_OK);

    CHECK(aw_scheduler_request_stop(s) == AW_OK);
    t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_STOPPED);
    aw_task_destroy(t);

    aw_manager_stats ms;
    CHECK(aw_manager_get_stats(m, &ms) == AW_OK);
    CHECK(ms.acquire_misses == 1 && ms.loads_succeeded == 1 && ms.acquire_hits == 2);
    CHECK(ms.rejections_unknown == 1 && ms.evictions_manual == 1);
    CHECK(ms.loads_failed == 0 && ms.evictions_lru == 0 && ms.evictions_trim == 0);

    CHECK(ms.acquire_misses == ms.loads_succeeded + ms.loads_failed);

    aw_scheduler_stats ss;
    CHECK(aw_scheduler_get_stats(s, &ss) == AW_OK);
    CHECK(ss.submitted == 5 && ss.dispatched == 4 && ss.completed == 2 &&
          ss.resource_unavailable == 1 && ss.failed == 1 && ss.stopped == 1 && ss.cancelled == 0 &&
          ss.queue_full == 0);
    CHECK(ss.pending_current == 0 && ss.running_current == 0 && ss.pending_peak >= 1);
    CHECK(ss.total_queue_wait_ns >= ss.max_queue_wait_ns);

    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
}

static void pressure_controller(void) {
    aw_memory_probe* p = NULL;
    aw_status status = aw_memory_probe_create(&p);
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__) || defined(_WIN32)
    CHECK(status == AW_OK && p);
#else
    if (status == AW_UNSUPPORTED) {
        CHECK(!p);
        return;
    }
    CHECK(status == AW_OK && p);
#endif
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_pressure_controller* ctrl = NULL;
    aw_pressure_controller_options opts = {UINT64_MAX, 0, 1024ULL * 1024ULL, 5000, 1};
    CHECK(aw_pressure_controller_create(&opts, &ctrl) == AW_OK && ctrl != NULL);
    aw_memory_pressure lp = AW_PRESSURE_CRITICAL;
    CHECK(aw_pressure_controller_last_pressure(ctrl, &lp) == AW_OK && lp == AW_PRESSURE_UNKNOWN);
    aw_pressure_result r;
    CHECK(aw_pressure_controller_refresh(ctrl, m, p, &r) == AW_OK);
    CHECK(r.applied && r.admission.remaining.present && r.admission.remaining.value == 0);
    CHECK(r.pressure == AW_PRESSURE_CRITICAL || r.pressure == AW_PRESSURE_UNKNOWN);
    CHECK(aw_pressure_controller_last_pressure(ctrl, &lp) == AW_OK && lp == r.pressure);
    aw_pressure_controller_destroy(ctrl);

    /* Default (NULL) options path. */
    ctrl = NULL;
    CHECK(aw_pressure_controller_create(NULL, &ctrl) == AW_OK && ctrl != NULL);
    CHECK(aw_pressure_controller_refresh(ctrl, m, p, &r) == AW_OK);
    CHECK(r.pressure >= AW_PRESSURE_UNKNOWN && r.pressure <= AW_PRESSURE_CRITICAL);
    aw_pressure_controller_destroy(ctrl);

    aw_manager_destroy(m);
    aw_memory_probe_destroy(p);
}

static void scheduler_aging(void) {
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler* s = NULL;
    aw_scheduler_options_ex opts = {1, 8, 10};
    CHECK(aw_scheduler_create_ex(m, &opts, &s) == AW_OK && s != NULL);
    aw_task* t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);

    /* NULL options selects core defaults. */
    s = NULL;
    CHECK(aw_scheduler_create_ex(m, NULL, &s) == AW_OK && s != NULL);
    t = submit(s, "model", work, &f);
    CHECK(wait_result(t).status == AW_TASK_COMPLETED);
    aw_task_destroy(t);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    CHECK(f.calls == 2 && f.loads == 1 && f.destroys == 1);
}

typedef struct multi_ctx {
    void* expected[2];
    unsigned executed;
    unsigned completed;
    unsigned destroyed;
    aw_task_result last_result;
} multi_ctx;
static aw_status multi_work(void* context, void* const* resources, size_t count,
                            const aw_stop_token* stop) {
    multi_ctx* ctx = context;
    uint32_t requested = 1;
    CHECK(resources != NULL && count == 2);
    CHECK(resources[0] == ctx->expected[0] && resources[1] == ctx->expected[1]);
    CHECK(aw_stop_requested(stop, &requested) == AW_OK && requested == 0);
    ++ctx->executed;
    return AW_OK;
}
static void multi_complete(void* context, const aw_task_result* result) {
    multi_ctx* ctx = context;
    CHECK(ctx->destroyed == 0 && result != NULL);
    ctx->last_result = *result;
    ++ctx->completed;
}
static void multi_destroy(void* context) {
    multi_ctx* ctx = context;
    ++ctx->destroyed;
}
static void submit_multi_ex(void) {
    fixture fa = {0}, fb = {0};
    aw_manager* m = NULL;
    CHECK(aw_manager_create(200, AW_EVICTION_LRU, &m) == AW_OK);
    aw_resource_spec sa = {"alpha", {30, 10, 5}, load, destroy, &fa};
    aw_resource_spec sb = {"beta", {30, 10, 5}, load, destroy, &fb};
    CHECK(aw_manager_register(m, &sa) == AW_OK);
    CHECK(aw_manager_register(m, &sb) == AW_OK);
    aw_scheduler* s = make_scheduler(m);

    /* Invalid calls must never invoke on_complete or context_destroy. */
    multi_ctx bad = {{&fb, &fa}, 0, 0, 0, {0}};
    aw_task* t = NULL;
    const char* dup_ids[] = {"alpha", "alpha"};
    const char* empty_elem[] = {"alpha", ""};
    const char* valid_ids[] = {"beta", "alpha"};
    CHECK(aw_scheduler_submit_multi_ex(s, NULL, 1, AW_PRIORITY_NORMAL, multi_work, multi_complete,
                                       multi_destroy, &bad, &t) == AW_INVALID_ARGUMENT &&
          !t);
    CHECK(aw_scheduler_submit_multi_ex(s, valid_ids, 0, AW_PRIORITY_NORMAL, multi_work,
                                       multi_complete, multi_destroy, &bad,
                                       &t) == AW_INVALID_ARGUMENT &&
          !t);
    CHECK(aw_scheduler_submit_multi_ex(s, empty_elem, 2, AW_PRIORITY_NORMAL, multi_work,
                                       multi_complete, multi_destroy, &bad,
                                       &t) == AW_INVALID_ARGUMENT &&
          !t);
    CHECK(aw_scheduler_submit_multi_ex(s, dup_ids, 2, AW_PRIORITY_NORMAL, multi_work,
                                       multi_complete, multi_destroy, &bad,
                                       &t) == AW_INVALID_ARGUMENT &&
          !t);
    CHECK(aw_scheduler_submit_multi_ex(s, valid_ids, 2, 99, multi_work, multi_complete,
                                       multi_destroy, &bad, &t) == AW_INVALID_ARGUMENT &&
          !t);
    CHECK(bad.executed == 0 && bad.completed == 0 && bad.destroyed == 0);

    /* Valid submission with ("beta", "alpha") delivers handles in caller order [fb, fa]. */
    multi_ctx ok = {{&fb, &fa}, 0, 0, 0, {0}};
    CHECK(aw_scheduler_submit_multi_ex(s, valid_ids, 2, AW_PRIORITY_HIGH, multi_work,
                                       multi_complete, multi_destroy, &ok, &t) == AW_OK &&
          t != NULL);
    aw_task_result res = wait_result(t);
    CHECK(res.status == AW_TASK_COMPLETED && ok.executed == 1 && ok.completed == 1 &&
          ok.destroyed == 1 && ok.last_result.status == AW_TASK_COMPLETED);
    aw_task_destroy(t);

    /* Partial failure releases acquired resource back to Ready. */
    const char* missing_ids[] = {"alpha", "missing"};
    multi_ctx miss = {{&fa, NULL}, 0, 0, 0, {0}};
    CHECK(aw_scheduler_submit_multi_ex(s, missing_ids, 2, AW_PRIORITY_NORMAL, multi_work,
                                       multi_complete, multi_destroy, &miss, &t) == AW_OK);
    res = wait_result(t);
    CHECK(res.status == AW_TASK_RESOURCE_UNAVAILABLE && res.acquire_status == AW_UNKNOWN_RESOURCE &&
          miss.executed == 0 && miss.completed == 1 && miss.destroyed == 1);
    aw_task_destroy(t);
    aw_resource_state st = AW_RESOURCE_UNLOADED;
    CHECK(aw_manager_get_state(m, "alpha", &st) == AW_OK && st == AW_RESOURCE_READY);

    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    CHECK(fa.loads == 1 && fa.destroys == 1 && fb.loads == 1 && fb.destroys == 1);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const char* name = argv[1];
    if (!strcmp(name, "scheduler"))
        scheduler();
    else if (!strcmp(name, "errors"))
        errors();
    else if (!strcmp(name, "lifetime"))
        lifetime();
    else if (!strcmp(name, "admission"))
        admission();
    else if (!strcmp(name, "probe"))
        probe();
    else if (!strcmp(name, "calibration"))
        calibration();
    else if (!strcmp(name, "estimate"))
        estimate();
    else if (!strcmp(name, "invalid"))
        invalid();
    else if (!strcmp(name, "submit_ex"))
        submit_ex();
    else if (!strcmp(name, "stop_callback"))
        stop_callback();
    else if (!strcmp(name, "unregister"))
        unregister_integration();
    else if (!strcmp(name, "stats"))
        stats();
    else if (!strcmp(name, "pressure_controller"))
        pressure_controller();
    else if (!strcmp(name, "scheduler_aging"))
        scheduler_aging();
    else if (!strcmp(name, "submit_multi_ex"))
        submit_multi_ex();
    else
        CHECK(0);
    return 0;
}
