// Exercise the internal selection policy without depending on the host scheduler.
#include "../vlang_thread.c"
#include <assert.h>

int main(void) {
    ThreadPool p = {0};
    Task low = {.qos = 1, .queued_at = 10};
    Task first = {.qos = 5, .queued_at = 20};
    Task second = {.qos = 5, .queued_at = 30};
    Task normal = {.qos = 0, .queued_at = 40};
    Task explicit_default = {.qos = 3, .queued_at = 50};
    assert(pick_queue(&p, 0) == NULL);
    enqueue_task(&p, &low);
    enqueue_task(&p, &first);
    enqueue_task(&p, &second);
    enqueue_task(&p, &normal);
    enqueue_task(&p, &explicit_default);
    assert(p.queued == 5);
    assert(p.queues[2].head == &normal && normal.next == &explicit_default);
    assert(pick_queue(&p, STARVE_NS + 9)->head == &first);
    assert(first.next == &second && second.next == NULL);
    assert(pick_queue(&p, STARVE_NS + 10)->head == &low);
    puts("task_queue_test: PASS");
    return 0;
}
