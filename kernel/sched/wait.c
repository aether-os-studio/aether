#include <kernel/wait.h>
#include <kernel/thread.h>
#include <kernel/scheduler.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/cpu.h>
#include <aether/syscall.h>

#define FUTEX_BUCKETS 256U
#define WAIT_POLL_NS UINT64_C(8000)

struct wait_group;

struct wait_node {
    struct wait_node *left;
    struct wait_node *right;
    struct wait_node *parent;
    uint32_t height;
};

struct futex_key {
    struct memory *memory;
    size_t offset;
};

struct wait_link {
    struct wait_group *group;
    union {
        struct {
            struct wait_link *next;
            struct wait_link *previous;
            struct wait_target target;
        };
        struct {
            struct wait_node futex_node;
            struct futex_key key;
        };
    };
};

/* Cached groups cover the common source counts. */
#define WAIT_CACHED_LINKS 2
#define WAIT_CACHED_MANY 16
#define WAIT_CACHE_LIMIT 32U

struct wait_group {
    struct wait_node deadline_node;
    /* The last thread capability cancels the wait before releasing it. */
    struct thread *thread;
    uint64_t deadline;
    size_t count;
    size_t capacity;
    /* Source links precede the futex links in the same allocation. */
    size_t futex_count;
    struct wait_group *cached_next;
    struct wait_link links[];
};

static struct wait_cache *group_cache(struct cpu *cpu, size_t capacity) {
    if (capacity == WAIT_CACHED_LINKS)
        return &cpu->waits[0];
    if (capacity == WAIT_CACHED_MANY)
        return &cpu->waits[1];
    return NULL;
}

/* Reuse this CPU's cached wait groups. */
static struct wait_group *group_alloc(size_t count) {
    if (count >
        (SIZE_MAX - sizeof(struct wait_group)) / sizeof(struct wait_link))
        return NULL;
    size_t links = count <= WAIT_CACHED_LINKS  ? WAIT_CACHED_LINKS
                   : count <= WAIT_CACHED_MANY ? WAIT_CACHED_MANY
                                               : count;
    struct wait_cache *cache = group_cache(arch_cpu_current(), links);
    if (cache != NULL) {
        uint64_t flags = arch_irq_save();
        struct wait_group *group = cache->first;
        if (group != NULL) {
            cache->first = group->cached_next;
            --cache->count;
        }
        arch_irq_restore(flags);
        if (group != NULL) {
            /* Registration overwrites the remaining fields. */
            group->count = 0;
            group->futex_count = 0;
            return group;
        }
    }
    struct wait_group *group =
        heap_alloc(sizeof(*group) + links * sizeof(struct wait_link));
    if (group != NULL) {
        group->count = 0;
        group->futex_count = 0;
        group->capacity = links;
    }
    return group;
}

static void group_free(struct wait_group *group) {
    struct wait_cache *cache = group_cache(arch_cpu_current(), group->capacity);
    if (cache != NULL) {
        uint64_t flags = arch_irq_save();
        /* A different CPU may perform every wakeup; bound its retained cache.
         */
        bool room = cache->count < WAIT_CACHE_LIMIT;
        if (room) {
            group->cached_next = cache->first;
            cache->first = group;
            ++cache->count;
        }
        arch_irq_restore(flags);
        if (room)
            return;
    }
    (void)heap_free(group);
}

void wait_cache_release(void) {
    struct cpu *cpu = arch_cpu_current();
    uint64_t flags = arch_irq_save();
    struct wait_group *groups[ARRAY_SIZE(cpu->waits)];
    for (size_t index = 0; index < ARRAY_SIZE(cpu->waits); ++index) {
        groups[index] = cpu->waits[index].first;
        cpu->waits[index] = (struct wait_cache){0};
    }
    arch_irq_restore(flags);
    for (size_t index = 0; index < ARRAY_SIZE(groups); ++index) {
        struct wait_group *group = groups[index];
        while (group != NULL) {
            struct wait_group *next = group->cached_next;
            (void)heap_free(group);
            group = next;
        }
    }
}

static struct spinlock lock;
static struct wait_node *deadlines;
static struct wait_group *first_deadline;
static struct wait_node *futex_buckets[FUTEX_BUCKETS];
static atomic_uint_fast64_t next_deadline = ATOMIC_VAR_INIT(UINT64_MAX);
static struct wait_group *pending_release;
static void release_group(struct wait_group *group);

uint64_t wait_lock(void) { return spin_lock_irqsave(&lock); }
void wait_unlock(uint64_t flags) {
    struct wait_group *groups = pending_release;
    pending_release = NULL;
    spin_unlock_irqrestore(&lock, flags);
    while (groups != NULL) {
        struct wait_group *next = groups->cached_next;
        release_group(groups);
        groups = next;
    }
}

/* Detach and wake under the lock; release resource pins after unlocking. */
static void defer_group(struct wait_group *group) {
    group->cached_next = pending_release;
    pending_release = group;
}

static void update_deadline(void) {
    atomic_store_explicit(&next_deadline,
                          first_deadline != NULL ? first_deadline->deadline
                                                 : UINT64_MAX,
                          memory_order_release);
}

static uint32_t tree_height(const struct wait_node *node) {
    return node != NULL ? node->height : 0;
}

static void tree_update_height(struct wait_node *node) {
    node->height = 1 + MAX(tree_height(node->left), tree_height(node->right));
}

static struct wait_node **tree_slot(struct wait_node **root,
                                    struct wait_node *node) {
    if (node->parent == NULL)
        return root;
    return node->parent->left == node ? &node->parent->left
                                      : &node->parent->right;
}

static struct wait_node *tree_rotate(struct wait_node **root,
                                     struct wait_node *node, bool left) {
    struct wait_node *pivot = left ? node->right : node->left;
    struct wait_node *middle = left ? pivot->left : pivot->right;
    *tree_slot(root, node) = pivot;
    pivot->parent = node->parent;
    node->parent = pivot;
    if (left) {
        node->right = middle;
        pivot->left = node;
    } else {
        node->left = middle;
        pivot->right = node;
    }
    if (middle != NULL)
        middle->parent = node;
    tree_update_height(node);
    tree_update_height(pivot);
    return pivot;
}

static void tree_balance(struct wait_node **root, struct wait_node *node) {
    while (node != NULL) {
        tree_update_height(node);
        int balance =
            (int)tree_height(node->left) - (int)tree_height(node->right);
        if (balance > 1) {
            if (tree_height(node->left->right) > tree_height(node->left->left))
                (void)tree_rotate(root, node->left, true);
            node = tree_rotate(root, node, false);
        } else if (balance < -1) {
            if (tree_height(node->right->left) >
                tree_height(node->right->right))
                (void)tree_rotate(root, node->right, false);
            node = tree_rotate(root, node, true);
        }
        node = node->parent;
    }
}

static struct wait_node *tree_minimum(struct wait_node *node) {
    while (node->left != NULL)
        node = node->left;
    return node;
}

static struct wait_node *tree_next(struct wait_node *node) {
    if (node->right != NULL)
        return tree_minimum(node->right);
    while (node->parent != NULL && node->parent->right == node)
        node = node->parent;
    return node->parent;
}

static void tree_remove(struct wait_node **root, struct wait_node *node) {
    struct wait_node *parent = node->parent;
    struct wait_node *replacement =
        node->left != NULL ? node->left : node->right;
    if (node->left != NULL && node->right != NULL) {
        replacement = tree_minimum(node->right);
        parent = replacement->parent;
        if (parent == node) {
            parent = replacement;
        } else {
            parent->left = replacement->right;
            if (replacement->right != NULL)
                replacement->right->parent = parent;
            replacement->right = node->right;
            replacement->right->parent = replacement;
        }
        replacement->left = node->left;
        replacement->left->parent = replacement;
    }
    *tree_slot(root, node) = replacement;
    if (replacement != NULL)
        replacement->parent = node->parent;
    tree_balance(root, parent);
}

static void tree_insert(struct wait_node **root, struct wait_node **slot,
                        struct wait_node *parent, struct wait_node *node) {
    *node = (struct wait_node){.parent = parent, .height = 1};
    *slot = node;
    tree_balance(root, parent);
}

static struct wait_group *deadline_group(struct wait_node *node) {
    return (struct wait_group *)node;
}

static struct wait_link *futex_link(struct wait_node *node) {
    return (void *)((uint8_t *)node - offsetof(struct wait_link, futex_node));
}

static struct wait_node **futex_bucket(const struct futex_key *key) {
    uintptr_t hash = ((uintptr_t)key->memory >> 4) ^ (key->offset >> 2);
    return &futex_buckets[hash % FUTEX_BUCKETS];
}

static int futex_compare(const struct futex_key *key,
                         const struct wait_link *link) {
    uintptr_t memory = (uintptr_t)key->memory;
    uintptr_t other = (uintptr_t)link->key.memory;
    if (memory != other)
        return memory < other ? -1 : 1;
    return (key->offset > link->key.offset) - (key->offset < link->key.offset);
}

static void deadline_remove(struct wait_group *group) {
    if (first_deadline == group)
        first_deadline = deadline_group(tree_next(&group->deadline_node));
    tree_remove(&deadlines, &group->deadline_node);
    update_deadline();
}

static void unlink_sources(struct wait_group *group) {
    for (size_t index = 0; index < group->count; ++index) {
        struct wait_link *link = &group->links[index];
        struct wait_source *source = link->target.source;
        if (link->previous != NULL)
            link->previous->next = link->next;
        else
            source->first = link->next;
        if (link->next != NULL)
            link->next->previous = link->previous;
        atomic_fetch_sub_explicit(&source->listeners, 1, memory_order_seq_cst);
        if (source->registered != NULL)
            atomic_fetch_sub_explicit(source->registered, 1,
                                      memory_order_seq_cst);
    }
}

static void release_group(struct wait_group *group) {
    for (size_t index = 0; index < group->futex_count; ++index)
        resource_put(&group->links[group->count + index].key.memory->resource);
    for (size_t index = 0; index < group->count; ++index)
        resource_put(group->links[index].target.resource);
    group_free(group);
}

static struct wait_group *remove_group(struct thread *thread) {
    struct wait_group *group = thread->wait;
    if (group == NULL)
        return NULL;
    thread->wait = NULL;
    for (size_t index = 0; index < group->futex_count; ++index) {
        struct wait_link *link = &group->links[group->count + index];
        tree_remove(futex_bucket(&link->key), &link->futex_node);
    }
    unlink_sources(group);
    if (group->deadline != UINT64_MAX)
        deadline_remove(group);
    return group;
}

bool wait_cancel_locked(struct thread *thread) {
    struct wait_group *group = remove_group(thread);
    if (group == NULL)
        return false;
    if (group->futex_count != 0)
        scheduler_wait_cancel(thread, AETHER_INTERRUPTED);
    defer_group(group);
    return true;
}

static void wake_group(struct wait_group *group, int result, bool preempt) {
    struct thread *thread = group->thread;
    (void)remove_group(thread);
    scheduler_wait_wake(thread, result, preempt);
    defer_group(group);
}

void wait_interrupt_locked(struct thread *thread) {
    if (thread->wait != NULL) {
        thread->interrupt_wait_pending = false;
        wake_group(thread->wait, AETHER_INTERRUPTED, false);
    }
}

void wait_notify(struct wait_source *source) {
    unsigned int notifier = (unsigned int)arch_cpu_current()->index + 1U;
    if (atomic_load_explicit(&source->notifier_cpu, memory_order_relaxed) !=
        notifier)
        atomic_store_explicit(&source->notifier_cpu, notifier,
                              memory_order_relaxed);
    /* Publish the sequence before deciding that no waiter registered. */
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&source->listeners, memory_order_acquire) == 0)
        return;
    uint64_t flags = wait_lock();
    while (source->first != NULL)
        wake_group(source->first->group, AETHER_OK, true);
    wait_unlock(flags);
}

uint64_t wait_next_deadline(void) {
    return atomic_load_explicit(&next_deadline, memory_order_acquire);
}

void wait_expire(uint64_t now) {
    if (now < wait_next_deadline())
        return;
    uint64_t flags = wait_lock();
    while (first_deadline != NULL && first_deadline->deadline <= now)
        wake_group(first_deadline,
                   first_deadline->futex_count != 0 ? AETHER_TIMED_OUT
                                                    : AETHER_OK,
                   false);
    wait_unlock(flags);
}

static void insert_deadline(struct wait_group *group, bool keeps_registers) {
    group->thread->wait_keeps_registers = keeps_registers;
    group->thread->wait = group;
    /* Infinite waits need no deadline entry. */
    if (LIKELY(group->deadline == UINT64_MAX))
        return;
    struct wait_node *parent = NULL;
    struct wait_node **slot = &deadlines;
    /* Equal deadlines retain registration order. */
    while (*slot != NULL) {
        parent = *slot;
        slot = group->deadline < deadline_group(parent)->deadline
                   ? &parent->left
                   : &parent->right;
    }
    tree_insert(&deadlines, slot, parent, &group->deadline_node);
    if (first_deadline == NULL || group->deadline < first_deadline->deadline)
        first_deadline = group;
    update_deadline();
#ifdef ARCH_TIMER_WAIT_DEADLINE
    arch_timer_wait_deadline(group->deadline);
#endif
}

static bool target_ready(const struct wait_target *target) {
    return atomic_load_explicit(target->source->sequence,
                                memory_order_acquire) != target->sequence ||
           atomic_load_explicit(target->source->closed, memory_order_acquire) !=
               0;
}

/* Resolve the futex word and retain its memory object. */
static int futex_mapping(uint64_t address, struct futex_key *key) {
    if ((address & (sizeof(uint32_t) - 1)) != 0)
        return AETHER_INVALID;
    struct page_mapping mapping;
    int result = address_space_lookup_page(
        thread_address_space(thread_current()), address, &mapping);
    if (result != AETHER_OK)
        return result;
    if (mapping.memory->kind != MEMORY_PAGED ||
        (mapping.protections & AETHER_PROT_READ) == 0) {
        resource_put(&mapping.memory->resource);
        return AETHER_DENIED;
    }
    *key = (struct futex_key){mapping.memory, mapping.offset};
    return AETHER_OK;
}

/* Read the current page under its owner's lock. A saved physical pointer may
 * be retired by a concurrent COW write between the two futex checks. */
static bool futex_value(const struct futex_key *mapping, uint32_t *value) {
    struct memory *memory = mapping->memory;
    size_t index = mapping->offset / PAGE_SIZE;
    while (memory != NULL) {
        uint64_t flags = spin_lock_irqsave(&memory->lock);
        const void *page = memory_page_owned(memory, index);
        struct memory *backing = memory->backing;
        if (page != NULL)
            *value =
                __atomic_load_n((const uint32_t *)((const char *)page +
                                                   mapping->offset % PAGE_SIZE),
                                __ATOMIC_SEQ_CST);
        spin_unlock_irqrestore(&memory->lock, flags);
        if (page != NULL)
            return true;
        memory = backing;
    }
    return false;
}

static int prepare_futex(const struct aether_futex_wait *word,
                         struct futex_key *key) {
    if (word->reserved)
        return AETHER_INVALID;
    int result = futex_mapping(word->address, key);
    if (result)
        return result;
    uint32_t value;
    if (!memory_page_read(key->memory, key->offset / PAGE_SIZE))
        result = AETHER_NO_MEMORY;
    else if (!futex_value(key, &value) || value != word->expected)
        result = AETHER_BUSY;
    if (result)
        resource_put(&key->memory->resource);
    return result;
}

static int wait_current_enter(const struct wait_target *targets, size_t count,
                              const struct aether_futex_wait *words,
                              size_t n_words, uint64_t deadline,
                              bool keeps_registers) {
    if (UNLIKELY((count && !targets) || (n_words && !words) ||
                 count > SIZE_MAX / sizeof(*targets) ||
                 n_words > SIZE_MAX / sizeof(*words) ||
                 count > SIZE_MAX - n_words ||
                 (!count && !n_words && deadline == UINT64_MAX)))
        return AETHER_INVALID;
    if (!n_words && deadline != UINT64_MAX && deadline <= arch_time_ns())
        return AETHER_OK;
    /* Callers hold the sources alive; register and recheck if still idle. */
    for (size_t index = 0; index < count; ++index) {
        const struct wait_target *target = &targets[index];
        if (target_ready(target))
            return AETHER_OK;
    }
    /* Poll briefly; registration rechecks readiness after linking. */
    if (count == 1 && !n_words) {
        uint64_t until = arch_time_ns() + WAIT_POLL_NS;
        if (deadline < until)
            until = deadline;
        for (unsigned int attempt = 0;; ++attempt) {
            if (!scheduler_can_poll(targets->source))
                break;
            if (target_ready(targets))
                return AETHER_OK;
            if ((attempt & 15U) == 0 && arch_time_ns() >= until)
                break;
            arch_relax();
        }
    }
    /* A contended word often changes before the trap. Check it before
     * allocating any wait links and recheck under the lock below. */
    struct futex_key key;
    int result = n_words ? prepare_futex(words, &key) : AETHER_OK;
    if (result)
        return result;
    struct thread *thread = thread_current();
    struct wait_group *group = group_alloc(count + n_words);
    if (UNLIKELY(group == NULL)) {
        if (n_words)
            resource_put(&key.memory->resource);
        return AETHER_NO_MEMORY;
    }
    group->thread = thread;
    group->deadline = deadline;
    for (size_t index = 0; index < count; ++index) {
        if (UNLIKELY(!resource_get(targets[index].resource))) {
            if (n_words)
                resource_put(&key.memory->resource);
            release_group(group);
            return AETHER_LIMIT;
        }
        group->links[index].group = group;
        group->links[index].target = targets[index];
        ++group->count;
    }
    for (size_t index = 0; index < n_words; ++index) {
        if (index && (result = prepare_futex(&words[index], &key))) {
            release_group(group);
            return result;
        }
        struct wait_link *link = &group->links[count + group->futex_count++];
        link->group = group;
        link->key = key;
    }
    uint64_t flags = wait_lock();
    if (UNLIKELY(thread->wait != NULL)) {
        wait_unlock(flags);
        release_group(group);
        return AETHER_BUSY;
    }
    for (size_t index = 0; index < count; ++index) {
        struct wait_link *link = &group->links[index];
        struct wait_source *source = link->target.source;
        link->previous = NULL;
        link->next = source->first;
        if (source->first != NULL)
            source->first->previous = link;
        source->first = link;
        atomic_fetch_add_explicit(&source->listeners, 1, memory_order_seq_cst);
        if (source->registered != NULL)
            atomic_fetch_add_explicit(source->registered, 1,
                                      memory_order_seq_cst);
    }
    bool ready = false;
    for (size_t index = 0; index < count; ++index) {
        const struct wait_target *target = &targets[index];
        if (atomic_load_explicit(target->source->sequence,
                                 memory_order_seq_cst) != target->sequence ||
            atomic_load_explicit(target->source->closed,
                                 memory_order_seq_cst) != 0)
            ready = true;
    }
    for (size_t index = 0; index < n_words; ++index) {
        uint32_t value;
        if (!futex_value(&group->links[count + index].key, &value) ||
            value != words[index].expected) {
            result = AETHER_BUSY;
            break;
        }
    }
    bool expired = deadline != UINT64_MAX && deadline <= arch_time_ns();
    if (expired && n_words && !ready && result == AETHER_OK)
        result = AETHER_TIMED_OUT;
    if (!ready && !expired && result == AETHER_OK)
        result = scheduler_wait_begin(thread, count && !n_words);
    if (ready || expired || result != AETHER_OK) {
        unlink_sources(group);
        wait_unlock(flags);
        release_group(group);
        return result;
    }
    for (size_t index = 0; index < n_words; ++index) {
        struct wait_link *link = &group->links[count + index];
        struct wait_node **root = futex_bucket(&link->key);
        struct wait_node **slot = root;
        struct wait_node *parent = NULL;
        while (*slot != NULL) {
            parent = *slot;
            slot = futex_compare(&link->key, futex_link(parent)) < 0
                       ? &parent->left
                       : &parent->right;
        }
        tree_insert(root, slot, parent, &link->futex_node);
    }
    insert_deadline(group, keeps_registers);
    wait_unlock(flags);
    return AETHER_OK;
}

int wait_current(const struct wait_target *targets, size_t count,
                 uint64_t deadline) {
    return wait_current_enter(targets, count, NULL, 0, deadline, false);
}

bool wait_current_installed(void) { return thread_current()->wait != NULL; }

int wait_current_preserving(const struct wait_target *targets, size_t count,
                            uint64_t deadline) {
    return wait_current_enter(targets, count, NULL, 0, deadline, true);
}

int wait_sources(const struct wait_target *targets, size_t count,
                 const struct aether_futex_wait *words, size_t n_words,
                 uint64_t deadline) {
    return wait_current_enter(targets, count, words, n_words, deadline, false);
}

int futex_wait(uint64_t address, uint32_t expected, uint64_t deadline) {
    const struct aether_futex_wait word = {.address = address,
                                           .expected = expected};
    return wait_sources(NULL, 0, &word, 1, deadline);
}

static uint32_t wake_key(struct futex_key mapping, uint32_t count) {
    uint64_t flags = wait_lock();
    uint32_t woken = 0;
    struct wait_node **root = futex_bucket(&mapping);
    while (woken < count) {
        /* One group can contain several aliases of the same futex key. */
        struct wait_node *node = *root;
        struct wait_node *first = NULL;
        while (node != NULL) {
            int compared = futex_compare(&mapping, futex_link(node));
            if (compared == 0)
                first = node;
            node = compared <= 0 ? node->left : node->right;
        }
        if (first == NULL)
            break;
        wake_group(futex_link(first)->group, AETHER_OK, true);
        ++woken;
    }
    wait_unlock(flags);
    return woken;
}

int64_t futex_wake(uint64_t address, uint32_t count) {
    struct futex_key mapping;
    int result = futex_mapping(address, &mapping);
    if (result != AETHER_OK)
        return result;
    uint32_t woken = wake_key(mapping, count);
    resource_put(&mapping.memory->resource);
    return woken;
}

/* A guard follows capability lifetime through duplication, cloning, program
 * replacement and abnormal termination. Hold a writable mapping reference to
 * prevent sealing. Only shared, stable pages qualify, never a private COW
 * page, a device register or a user-supplied page fault handler. */
struct futex_guard {
    struct resource resource;
    struct futex_key key;
};

static void guard_notify(struct resource *resource) {
    struct futex_guard *guard = (struct futex_guard *)resource;
    const struct futex_key *key = &guard->key;
    uint64_t flags = spin_lock_irqsave(&key->memory->lock);
    void *page = memory_page_owned(key->memory, key->offset / PAGE_SIZE);
    uint32_t *word = (void *)((char *)page + key->offset % PAGE_SIZE);
    __atomic_store_n(word, 1, __ATOMIC_SEQ_CST);
    spin_unlock_irqrestore(&key->memory->lock, flags);
    (void)wake_key(*key, UINT32_MAX);
}

static void guard_destroy(struct resource *resource) {
    struct futex_guard *guard = (struct futex_guard *)resource;
    struct memory *memory = guard->key.memory;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    --memory->futex_guards;
    spin_unlock_irqrestore(&memory->lock, flags);
    memory_mapping_release(memory, 1, AETHER_PROT_WRITE);
}

struct resource *futex_guard_create(uint64_t address, int *error) {
    static const struct resource_ops ops = {guard_notify, guard_destroy};
    *error = AETHER_INVALID;
    if (address % sizeof(uint32_t))
        return NULL;
    struct page_mapping mapping;
    *error = address_space_lookup_page(thread_address_space(thread_current()),
                                       address, &mapping);
    if (*error)
        return NULL;
    struct memory *memory = mapping.memory;
    struct futex_guard *guard = NULL;
    if (memory->kind != MEMORY_PAGED ||
        !(mapping.protections & AETHER_PROT_WRITE)) {
        *error = AETHER_DENIED;
        goto release;
    }
    *error = memory_mapping_acquire(memory, 1, AETHER_PROT_WRITE);
    if (*error)
        goto release;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    bool stable = memory->clone_shared && !memory->private_anonymous &&
                  !memory->pager && !memory->cow;
    if (stable)
        ++memory->futex_guards;
    spin_unlock_irqrestore(&memory->lock, flags);
    if (!stable) {
        *error = AETHER_DENIED;
        memory_mapping_release(memory, 1, AETHER_PROT_WRITE);
        goto release;
    }
    if (memory_page(memory, mapping.offset / PAGE_SIZE))
        guard = heap_alloc(sizeof(*guard));
    if (!guard) {
        flags = spin_lock_irqsave(&memory->lock);
        --memory->futex_guards;
        spin_unlock_irqrestore(&memory->lock, flags);
        memory_mapping_release(memory, 1, AETHER_PROT_WRITE);
        *error = AETHER_NO_MEMORY;
    } else {
        guard->key = (struct futex_key){memory, mapping.offset};
        resource_init(&guard->resource, AETHER_FUTEX_GUARD, &ops);
    }
release:
    resource_put(&memory->resource);
    return guard ? &guard->resource : NULL;
}
