#include "job.h"

static const size_t JOB_LOG_LINES = 1000;

static void load_details(Job *job)
{
    job->result = manager_details(job->arena, &job->manager, &job->unit, &job->fields, &job->err);
    if (job->result == ERR_OK) {
        job->log_result = manager_logs(job->arena, &job->manager, &job->unit, &job->fields, JOB_LOG_LINES, &job->log,
                                       &job->log_err);
    }
}

// find_and_act reads the unit again, since what to do depends on its state now.
static void find_and_act(Job *job)
{
    Unit unit;
    job->result = manager_find(job->arena, &job->manager, job->unit.name, &unit, &job->err);
    if (job->result == ERR_OK) {
        job->result = manager_act(job->arena, &job->manager, &unit, job->action, &job->err);
    }
}

static void *run_job(void *argument)
{
    Job *job = argument;
    switch (job->kind) {
    case JOB_LIST:
        job->result = manager_list(job->arena, &job->manager, &job->units, &job->err);
        break;
    case JOB_DETAILS:
        load_details(job);
        break;
    case JOB_ACTION:
        find_and_act(job);
        break;
    case JOB_KINDS:
        break;
    }
    bool pushed = queue_push(job->finished, job);
    unused(pushed); // The queue is never closed.
    return nullptr;
}

static Unit unit_clone(Arena *arena, const Unit *unit)
{
    Unit copy = *unit;
    copy.name = str_copy(arena, unit->name);
    copy.description = str_copy(arena, unit->description);
    copy.path = str_copy(arena, unit->path);
    return copy;
}

Error job_start(const Job *request, Job **job, Err *err)
{
    Arena *arena = arena_create(0);
    Job *started = arena_push(arena, sizeof *started);
    *started = (Job){
        .arena = arena,
        .kind = request->kind,
        .manager = request->manager,
        .unit = unit_clone(arena, &request->unit),
        .action = request->action,
        .finished = request->finished,
    };
    cancel_init(&started->cancel);
    started->manager.cancel = &started->cancel;
    Error status = thread_start(&started->thread, run_job, started, err);
    if (status != ERR_OK) {
        cancel_destroy(&started->cancel);
        arena_destroy(arena);
        return status;
    }
    *job = started;
    return ERR_OK;
}

void job_destroy(Job *job)
{
    thread_join(&job->thread);
    cancel_destroy(&job->cancel);
    arena_destroy(job->arena);
}
