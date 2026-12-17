#pragma once

#include "manager.h"
#include "mc/concurrency/queue.h"
#include "mc/platform/platform.h"

// Job is one call to the service manager on a thread of its own, so that a
// slow launchctl or systemctl never holds up a key.
typedef enum JobKind { JOB_LIST, JOB_DETAILS, JOB_ACTION, JOB_KINDS } JobKind;

// The thread owns the job from job_start until it has pushed it to finished,
// except cancel, which any thread may request. Everything it loads lives in
// arena. unit is whose details to load or what action is for.
typedef struct Job {
    Arena *arena;
    JobKind kind;
    Manager manager;
    Unit unit;
    Action action;
    Queue *finished;
    Cancel cancel;
    Thread thread;

    Error result;
    Err err;
    UnitList units;   // JOB_LIST
    FieldList fields; // JOB_DETAILS
    String log;       // JOB_DETAILS, when log_result is ERR_OK
    Error log_result;
    Err log_err;
} Job;

// job_start runs a copy of request's kind, manager, unit, action and finished,
// and stores the job, which the caller takes from finished and destroys.
[[nodiscard]] Error job_start(const Job *request, Job **job, Err *err);
// job_destroy waits for the job's thread to end and frees the job.
void job_destroy(Job *job);
