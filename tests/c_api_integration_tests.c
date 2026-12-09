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
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){0, 1}, &b) == AW_OK);
    CHECK(b.remaining.present && b.remaining.value == 0);
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){100, 1}, &a) == AW_BUSY);
    aw_scheduler* s = make_scheduler(m);
    aw_task* t = submit(s, "model", work, &f);
    aw_task_result r = wait_result(t);
    CHECK(r.status == AW_TASK_RESOURCE_UNAVAILABLE && r.acquire_status == AW_MEMORY_PRESSURE);
    aw_task_destroy(t);
    CHECK(aw_manager_get_admission(m, &a) == AW_OK);
    CHECK(aw_manager_update_admission(m, a.revision, (aw_optional_bytes){0, 0}, &b) == AW_OK);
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
    if (status == AW_UNSUPPORTED) {
        CHECK(!p);
        return;
    }
    CHECK(status == AW_OK && p);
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
    o.proportional = (aw_optional_bytes){pss, 1};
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
    work_samples[0].sampled_at_ns = 2;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &r) == AW_OK);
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
    CHECK(aw_manager_raise_estimate(m, "model", (aw_memory_estimate){60, 0, 0}) ==
          AW_ESTIMATE_REJECTED);
    aw_lease_destroy(lease);
    CHECK(aw_manager_unload(m, "model") == AW_OK);
    CHECK(aw_manager_raise_estimate(m, "model", (aw_memory_estimate){UINT64_MAX, 0, 0}) ==
          AW_ESTIMATE_REJECTED);
    CHECK(aw_manager_raise_estimate(m, "other", (aw_memory_estimate){0}) == AW_UNKNOWN_RESOURCE);
    aw_manager_destroy(m);
}
static void invalid(void) {
    aw_scheduler* s = NULL;
    CHECK(aw_scheduler_create(NULL, NULL, &s) == AW_INVALID_ARGUMENT && !s);
    fixture f = {0};
    aw_manager* m = make_manager(&f);
    aw_scheduler_options options = {0, 1};
    CHECK(aw_scheduler_create(m, &options, &s) == AW_INVALID_ARGUMENT && !s);
    s = make_scheduler(m);
    aw_task* t = NULL;
    CHECK(aw_scheduler_submit(s, "model", 99, work, &f, &t) == AW_INVALID_ARGUMENT && !t);
    aw_task_result r = {AW_TASK_FAILED, 99, 99};
    CHECK(aw_task_wait(NULL, 0, &r) == AW_INVALID_ARGUMENT && r.callback_status == 0);
    aw_admission_snapshot a;
    CHECK(aw_manager_update_admission(m, 0, (aw_optional_bytes){1, 2}, &a) == AW_INVALID_ARGUMENT);
    aw_calibration_run run = {0};
    run.loading_count = 1;
    aw_calibration_result cr;
    CHECK(aw_calibrate_memory(&run, (aw_memory_estimate){0}, NULL, &cr) == AW_INVALID_ARGUMENT);
    aw_scheduler_destroy(s);
    aw_manager_destroy(m);
    aw_task_destroy(NULL);
    aw_scheduler_destroy(NULL);
    aw_memory_probe_destroy(NULL);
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
    else
        CHECK(0);
    return 0;
}
