#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../kernel/init/uts.c"
static unsigned locked;
static struct task *current;
struct task *sched_current_task(void) { return current; }
void *kernel_malloc(size_t size) { assert(!locked); return malloc(size); }
void kernel_free(void *memory) { assert(!locked); free(memory); }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ (void)lock; assert(!locked); locked=1; *flags=0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)lock; (void)flags; assert(locked); locked=0; }
int main(void)
{
    char host[65],domain[65],full[64]; memset(full,'x',sizeof(full));
    linux_uts_names(host,domain);
    assert(!strcmp(host,"reliefos") && !strcmp(domain,"(none)"));
    assert(linux_uts_set("test-host",9,0)==0); linux_uts_names(host,domain);
    assert(!strcmp(host,"test-host") && !strcmp(domain,"(none)"));
    assert(linux_uts_set(full,64,0)==0); linux_uts_names(host,domain); assert(!memcmp(host,full,64) && !host[64]);
    assert(linux_uts_set(full,65,0)==-22);
    assert(linux_uts_set(NULL,1,0)==-22);
    linux_uts_names(host,domain); assert(!memcmp(host,full,64) && !host[64]);
    assert(linux_uts_set("abc",3,1)==0); linux_uts_names(host,domain); assert(!strcmp(domain,"abc"));
    assert(linux_uts_set(NULL,0,0)==0); linux_uts_names(host,domain); assert(!host[0]);
    assert(linux_uts_set(NULL,1,1)==-22);
    linux_uts_names(host,domain); assert(!host[0] && !strcmp(domain,"abc"));
    puts("PASS initial and shared UTS names, length boundaries and atomic invalid-input rejection");
}
