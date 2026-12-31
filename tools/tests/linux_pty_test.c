/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <linux/fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/usercopy.h>
#include "../../drivers/tty/tty.h"

static struct tty_driver driver = {.type = TTY_DRIVER_TYPE_PTY, .subtype = PTY_TYPE_SLAVE};
static struct file file = {.f_flags = O_NONBLOCK};
static u8 output[4096];
static size_t output_length, output_capacity = sizeof(output);
static unsigned int wakes, signals;

void *kernel_malloc(size_t bytes) { return malloc(bytes); }
void kernel_free(void *ptr) { free(ptr); }

void __mutex_init(struct mutex *lock, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    memset(lock, 0, sizeof(*lock));
}

int mutex_trylock(struct mutex *lock)
{
    assert(!atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 1);
    return 1;
}
void mutex_lock(struct mutex *lock) { assert(mutex_trylock(lock)); }
int mutex_lock_interruptible(struct mutex *lock) { mutex_lock(lock); return 0; }
void mutex_unlock(struct mutex *lock)
{
    assert(atomic_long_read(&lock->owner) == 1);
    atomic_long_set(&lock->owner, 0);
}

static unsigned int output_room(struct tty_struct *tty)
{
    return tty->flow.stopped ? 0 : output_capacity - output_length;
}

static ssize_t write_output(struct tty_struct *tty, const u8 *bytes, size_t count)
{
    size_t room = output_room(tty);
    if (count > room)
        count = room;
    memcpy(output + output_length, bytes, count);
    output_length += count;
    return count;
}

static const struct tty_operations operations = {.write = write_output, .write_room = output_room};

unsigned int tty_write_room(struct tty_struct *tty) { return tty->ops->write_room(tty); }
void tty_driver_flush_buffer(struct tty_struct *tty) { (void)tty; output_length = 0; }
void tty_buffer_flush_work(struct tty_port *port) { assert(!port); }
void tty_wakeup(struct tty_struct *tty) { assert(tty); }
void tty_signal(struct tty_struct *tty, int sig) { assert(tty && sig == 2); ++signals; }
void pty_packet_event(struct tty_struct *tty, u8 set, u8 clear)
{ (void)tty; (void)set; (void)clear; abort(); }

int __wake_up(wait_queue_head_t *head, unsigned int mode, int count, void *key)
{
    (void)head;
    (void)mode;
    (void)count;
    (void)key;
    return ++wakes;
}

/* The fixture exercises nonblocking I/O on a kernel-backed iterator. */
struct workqueue_struct *system_wq;

bool queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work)
{ (void)cpu; (void)queue; (void)work; abort(); }
void init_wait_entry(wait_queue_entry_t *entry, int flags) { (void)entry; (void)flags; abort(); }
long prepare_to_wait_event(wait_queue_head_t *head, wait_queue_entry_t *entry, int state)
{ (void)head; (void)entry; (void)state; abort(); }
void finish_wait(wait_queue_head_t *head, wait_queue_entry_t *entry)
{ (void)head; (void)entry; abort(); }
long __wait_event_schedule(wait_queue_entry_t *entry, long timeout)
{ (void)entry; (void)timeout; abort(); }
struct task_struct *sched_current_task(void) { abort(); }
int user_copy_to_task(struct task_struct *task, uint64_t address, const void *source, uint64_t size)
{ (void)task; (void)address; (void)source; (void)size; abort(); }
int user_copy_from_task(struct task_struct *task, void *dest, uint64_t address, uint64_t size)
{ (void)task; (void)dest; (void)address; (void)size; abort(); }

#define CANONICAL (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN)

static struct tty_struct terminal(void)
{
    return (struct tty_struct){
        .driver = &driver, .ops = &operations,
        .termios = {
            .c_iflag = ICRNL | IXON | IUTF8, .c_oflag = OPOST | ONLCR, .c_lflag = CANONICAL,
            .c_cc = {[VINTR] = 3, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4, [VMIN] = 1,
                     [VSTART] = 17, [VSTOP] = 19, [VWERASE] = 23, [VLNEXT] = 22},
        },
    };
}

static void feed(struct tty_struct *tty, const void *text, size_t size)
{
    assert(n_tty_receive_buf2(tty, text, NULL, size) == size);
}

static ssize_t read_pty(struct tty_struct *tty, void *data, size_t size)
{
    struct iov_iter iter;
    struct kvec vec = {.iov_base = data, .iov_len = size};
    iov_iter_kvec(&iter, ITER_DEST, &vec, 1, size);
    return n_tty_read(tty, &file, &iter);
}

static ssize_t write_pty(struct tty_struct *tty, void *data, size_t size)
{
    struct iov_iter iter;
    struct kvec vec = {.iov_base = data, .iov_len = size};
    iov_iter_kvec(&iter, ITER_SOURCE, &vec, 1, size);
    return n_tty_write(tty, &file, &iter);
}

static void expect_line(struct tty_struct *tty, const char *expected, size_t length)
{
    char data[64];
    assert(read_pty(tty, data, sizeof(data)) == (ssize_t)length);
    assert(!memcmp(data, expected, length));
}

static void canonical_input(void)
{
    struct tty_struct tty = terminal();
    assert(!n_tty_open(&tty));
    feed(&tty, "ab\177C", 4);
    assert(!(n_tty_poll(&tty, &file, NULL) & POLLIN) && !wakes);
    char data[1];
    assert(read_pty(&tty, data, sizeof(data)) == -EAGAIN);
    feed(&tty, "\r", 1);
    assert((n_tty_poll(&tty, &file, NULL) & POLLIN) && wakes);
    expect_line(&tty, "aC\n", 3);
    assert(output_length == 8 && !memcmp(output, "ab\b \bC\r\n", 8));

    feed(&tty, "alpha beta \027\n", 13);
    expect_line(&tty, "alpha \n", 7);
    feed(&tty, "A\303\251\177\n", 5);
    expect_line(&tty, "A\n", 2);
    feed(&tty, "\026\004\n", 3);
    expect_line(&tty, "\004\n", 2);
    feed(&tty, "\004one\ntwo\n", 9);
    assert(n_tty_poll(&tty, &file, NULL) & POLLIN);
    expect_line(&tty, "", 0);
    expect_line(&tty, "one\n", 4);
    expect_line(&tty, "two\n", 4);
    feed(&tty, "discard\003", 8);
    assert(signals == 1 && read_pty(&tty, data, sizeof(data)) == -EAGAIN);
    n_tty_close(&tty);
}

static void queue_and_output_boundaries(void)
{
    struct tty_struct tty = terminal();
    tty.termios.c_lflag &= ~ECHO;
    assert(!n_tty_open(&tty));
    unsigned char data[4097], received[4097];
    memset(data, 'x', sizeof(data));
    size_t room = tty.receive_room;
    assert(room < sizeof(data) - 1);
    feed(&tty, data, sizeof(data));
    feed(&tty, "\n", 1);
    assert(read_pty(&tty, received, sizeof(received)) == (ssize_t)room + 1);
    assert(!memcmp(data, received, room) && received[room] == '\n');

    struct ktermios old = tty.termios;
    tty.termios.c_lflag &= ~ICANON;
    n_tty_set_termios(&tty, &old);
    assert(n_tty_receive_buf2(&tty, data, NULL, sizeof(data)) == room);
    assert(n_tty_receive_buf2(&tty, data, NULL, 1) == 0);
    assert(read_pty(&tty, received, sizeof(received)) == (ssize_t)room);

    output_length = 0;
    output_capacity = 1;
    char nl = '\n';
    assert(write_pty(&tty, &nl, 1) == -EAGAIN && !output_length);
    output_capacity = 2;
    assert(write_pty(&tty, &nl, 1) == 1);
    assert(output_length == 2 && !memcmp(output, "\r\n", 2));

    output_length = 0;
    output_capacity = sizeof(output);
    feed(&tty, "\023", 1);
    assert(!(n_tty_poll(&tty, &file, NULL) & POLLOUT));
    assert(write_pty(&tty, data, 1) == -EAGAIN);
    feed(&tty, "\021", 1);
    assert(n_tty_poll(&tty, &file, NULL) & POLLOUT);
    assert(write_pty(&tty, data, 1) == 1 && output[0] == 'x');
    n_tty_close(&tty);
}

int main(void)
{
    canonical_input();
    queue_and_output_boundaries();
    puts("Linux N_TTY input, UTF-8 erase, EOF, signal, queue limits and output flow passed");
}
