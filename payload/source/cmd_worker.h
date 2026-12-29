#ifndef CMD_WORKER_H
#define CMD_WORKER_H

/*
 * The thread that runs what clients ask the Hub to send: the device commands of the WebSocket,
 * MQTT and Logitech (port 8088) clients, the jobs queued from them (hub_mqtt.c) and the steps of
 * device macros. A send waits for the gap before it (interDeviceDelay, 500 ms by default) and for
 * the infrared code itself. On the main loop, which did this before, every other client waited
 * with it: events (a remote's key, a state), acks, new connections.
 *
 * One thread, first come first served: commands keep the order in which they were read.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Who asked: a WebSocket client (its socket and ws_client_gen()), or one of these with gen 0 */
#define CMD_LANE_MQTT (-1)
#define CMD_LANE_CHANNEL (-2) /* the digits of a Logitech client's changeChannel */

/* Items of one client that may wait. A client with this many, or the broker, is not read until one
 * is done (hub_daemon.c, hub_mqtt_tick()), so nothing is lost; a Logitech client is read when none
 * is left. */
#define CMD_LANE_MAX 16

/* What cancel_commands and cancel_activity take out of the queue */
#define CMD_WORK_KEEP   0 /* always runs: a release, so no key stays down */
#define CMD_WORK_SEND   1 /* sends a command */
#define CMD_WORK_SWITCH 2 /* changes the activity or the power of devices */

/* Runs the item, or with cancelled 1 only answers and frees it */
typedef void (*cmd_work_fn)(void *arg, int cancelled);

/* tick: what is due besides the items (a job's next step), also called after every item. next:
 * milliseconds until the next tick is due, -1 for none. cancelled: an item returned that
 * cmd_worker_cancel() asked for while it ran; what it started (a macro, a job) has to go too, before
 * the next tick. switches: it was a CMD_WORK_SWITCH. Returns 0, -1 when there is no thread:
 * the main loop then runs everything itself, as cmd_worker_submit() tells its callers. */
int cmd_worker_start(void (*tick)(void), int (*next)(void), void (*cancelled)(int switches));
/* Ends the thread after the item it runs; waiting items are freed as cancelled */
void cmd_worker_stop(void);
int cmd_worker_running(void);

/* 0: taken, fn runs on the thread. -1: no thread, the caller runs it and keeps arg. */
int cmd_worker_submit(int fd, unsigned int gen, int kind, cmd_work_fn fn, void *arg);
/* Items of this client that wait or run */
int cmd_worker_waiting(int fd, unsigned int gen);
/* Takes the waiting items of these kinds (CMD_WORK_SEND | CMD_WORK_SWITCH) out, calls their fn as
 * cancelled and returns how many. One of them that runs is not stopped: see cmd_worker_start() */
int cmd_worker_cancel(int kinds);
/* Something may be due now: tick runs again */
void cmd_worker_wake(void);

#ifdef __cplusplus
}
#endif

#endif /* CMD_WORKER_H */
