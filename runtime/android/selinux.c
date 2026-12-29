#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "android/selinux.h"

#define LABEL_MAX 256
#define LABEL_INIT "u:r:init:s0"

// Labels are few and live forever, so tasks can share and copy pointers.
static const char *intern(const char *s, size_t n) {
    static struct label { struct label *next; char text[]; } *all;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    n = strnlen(s, n);
    while (n && s[n - 1] == '\n') n--;
    if (!n || n >= LABEL_MAX) return NULL;
    pthread_mutex_lock(&lock);
    struct label *l = all;
    while (l && (strncmp(l->text, s, n) || l->text[n])) l = l->next;
    if (!l && (l = malloc(sizeof *l + n + 1))) {
        memcpy(l->text, s, n); l->text[n] = 0;
        l->next = all; all = l;
    }
    pthread_mutex_unlock(&lock);
    return l ? l->text : NULL;
}

// Programs are labelled by the policy's own convention, NAME_exec, from which
// follows the domain they start in; other files by where they are.
const char *selinux_file_label(const char *path, mode_t_ mode) {
    static const struct { const char *path, *label; } places[] = {
        {"/dev/", "u:object_r:device:s0"}, {"/proc/", "u:object_r:proc:s0"}, {"/sys/", "u:object_r:sysfs:s0"},
        {"/data/app/", "u:object_r:apk_data_file:s0"}, {"/data/data/", "u:object_r:app_data_file:s0:c512,c768"},
        {"/data/user", "u:object_r:app_data_file:s0:c512,c768"}, {"/data/", "u:object_r:system_data_file:s0"},
        {"/vendor/", "u:object_r:vendor_file:s0"},
    };
    if (!strncmp(path, "/sys/fs/bpf", 11)) return strncmp(path + 11, "/net_shared", 11) ? "u:object_r:fs_bpf:s0" : "u:object_r:fs_bpf_net_shared:s0";
    if (!strcmp(path, "/apex/com.android.tethering/bin/for-system/clatd")) return "u:object_r:clatd_exec:s0";
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (S_ISREG(mode) && name - path >= 5 && !strncmp(name - 5, "/bin/", 5)) {
        if (!strncmp(name, "app_process", 11)) return "u:object_r:zygote_exec:s0";
        char label[LABEL_MAX];
        snprintf(label, sizeof label, "u:object_r:%.200s_exec:s0", name);
        for (char *p = label + 11; *p && *p != ':'; p++) if (*p == '-' || *p == '.' || *p == '@') *p = '_';
        return intern(label, sizeof label);
    }
    for (unsigned i = 0; i < sizeof places / sizeof *places; i++)
        if (!strncmp(path, places[i].path, strlen(places[i].path))) return places[i].label;
    return "u:object_r:system_file:s0";
}

const char *selinux_task_label(pid_t_ pid) {
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    const char *label = task && task->selinux.current ? task->selinux.current : LABEL_INIT;
    unlock(&pids_lock);
    return label;
}

void selinux_exec(struct task *task) {
    if (task->selinux.exec) task->selinux.current = task->selinux.exec;
    task->selinux.exec = task->selinux.fscreate = task->selinux.sockcreate = NULL;
}

// --- /proc/PID/attr

static const char **attr_of(struct task *task, const char *name) {
    switch (name[0]) {
        case 'c': return &task->selinux.current;
        case 'e': return &task->selinux.exec;
        case 'f': return &task->selinux.fscreate;
        case 's': return &task->selinux.sockcreate;
    }
    return NULL;
}
static int attr_show(struct proc_entry *entry, struct proc_data *buf) {
    lock(&pids_lock);
    struct task *task = pid_get_task(entry->pid);
    const char **attr = task ? attr_of(task, entry->meta->name) : NULL;
    const char *label = attr ? *attr : NULL;
    unlock(&pids_lock);
    if (!task) return _ESRCH;
    if (!label && (entry->meta->name[0] == 'c' || entry->meta->name[0] == 'p')) label = LABEL_INIT;
    if (label) proc_buf_append(buf, label, strlen(label) + 1);
    return 0;
}
static ssize_t attr_write(struct proc_entry *entry, struct proc_data *data, off_t UNUSED(off)) {
    if (entry->pid != current->pid && entry->pid != current->tgid) return _EACCES;
    const char **attr = attr_of(current, entry->meta->name);
    if (!attr) return _EINVAL;
    const char *label = intern(data->data, data->size);
    if (!label && attr == &current->selinux.current) return _EINVAL;
    *attr = label;                         // nothing: back to the default
    if (attr == &current->selinux.current) {   // of the process
        struct task *thread;
        lock(&pids_lock);
        list_for_each_entry(&current->group->threads, thread, group_links) thread->selinux.current = label;
        unlock(&pids_lock);
    }
    return data->size;
}
#define ATTR(name) {name, S_IFREG | 0666, .show = attr_show, .pwrite = attr_write}
struct proc_children selinux_attr_children = PROC_CHILDREN({
    ATTR("current"), ATTR("exec"), ATTR("fscreate"), ATTR("keycreate"), ATTR("prev"), ATTR("sockcreate"),
});

// --- /sys/fs/selinux. A question is written, and its answer read back by the
// same thread.

static _Thread_local char answer[LABEL_MAX + 8];
static int answer_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_buf_append(buf, answer, strlen(answer) + 1);
    return 0;
}
static ssize_t access_write(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    strcpy(answer, "ffffffff ffffffff 0 ffffffff 1 1");    // allowed .. auditdeny seqno permissive
    return data->size;
}
static ssize_t context_write(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    snprintf(answer, sizeof answer, "%.*s", (int) strnlen(data->data, data->size), data->data);
    return data->size;
}
static ssize_t create_write(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    char text[2 * LABEL_MAX + 32], source[LABEL_MAX], target[LABEL_MAX];
    if (data->size >= sizeof text) return _EINVAL;
    memcpy(text, data->data, data->size); text[data->size] = 0;
    if (sscanf(text, "%255s %255s", source, target) != 2) return _EINVAL;
    char *type = strstr(target, ":object_r:"), *end = type ? strstr(type, "_exec:") : NULL;
    if (end) snprintf(answer, sizeof answer, "u:r:%.*s:s0", (int) (end - (type + 10)), type + 10);
    else strcpy(answer, target);
    return data->size;
}
static ssize_t ignore_write(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) { return data->size; }
static int zero_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) { proc_printf(buf, "0"); return 0; }
static int one_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) { proc_printf(buf, "1"); return 0; }
static int version_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) { proc_printf(buf, "33"); return 0; }

// The classes and permissions that programs ask about by name.
static int perm_show(struct proc_entry *entry, struct proc_data *buf);
static int class_show(struct proc_entry *entry, struct proc_data *buf);
#define PERM(name) {name, S_IFREG | 0444, .show = perm_show}
static struct proc_children property_service_perms = PROC_CHILDREN({
    PERM("set"),
});
static struct proc_children property_service_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &property_service_perms},
});
static struct proc_children service_manager_perms = PROC_CHILDREN({
    PERM("add"), PERM("find"), PERM("list"),
});
static struct proc_children service_manager_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &service_manager_perms},
});
static struct proc_children hwservice_manager_perms = PROC_CHILDREN({
    PERM("add"), PERM("find"), PERM("list"),
});
static struct proc_children hwservice_manager_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &hwservice_manager_perms},
});
static struct proc_children binder_perms = PROC_CHILDREN({
    PERM("impersonate"), PERM("call"), PERM("set_context_mgr"), PERM("transfer"),
});
static struct proc_children binder_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &binder_perms},
});
static struct proc_children process_perms = PROC_CHILDREN({
    PERM("fork"), PERM("transition"), PERM("sigchld"), PERM("sigkill"), PERM("sigstop"), PERM("signull"), PERM("signal"), PERM("ptrace"), PERM("getsched"), PERM("setsched"), PERM("getattr"), PERM("setexec"), PERM("dyntransition"), PERM("setcurrent"),
});
static struct proc_children process_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &process_perms},
});
static struct proc_children file_perms = PROC_CHILDREN({
    PERM("ioctl"), PERM("read"), PERM("write"), PERM("create"), PERM("getattr"), PERM("setattr"), PERM("lock"), PERM("relabelfrom"), PERM("relabelto"), PERM("append"), PERM("map"), PERM("unlink"), PERM("link"), PERM("rename"), PERM("execute"), PERM("open"), PERM("execute_no_trans"), PERM("entrypoint"),
});
static struct proc_children file_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &file_perms},
});
static struct proc_children dir_perms = PROC_CHILDREN({
    PERM("ioctl"), PERM("read"), PERM("write"), PERM("create"), PERM("getattr"), PERM("setattr"), PERM("lock"), PERM("relabelfrom"), PERM("relabelto"), PERM("append"), PERM("unlink"), PERM("link"), PERM("rename"), PERM("execute"), PERM("open"), PERM("add_name"), PERM("remove_name"), PERM("reparent"), PERM("search"), PERM("rmdir"),
});
static struct proc_children dir_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &dir_perms},
});
static struct proc_children fd_perms = PROC_CHILDREN({
    PERM("use"),
});
static struct proc_children fd_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &fd_perms},
});
static struct proc_children sock_file_perms = PROC_CHILDREN({
    PERM("read"), PERM("write"), PERM("create"), PERM("getattr"), PERM("setattr"), PERM("unlink"), PERM("open"),
});
static struct proc_children sock_file_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &sock_file_perms},
});
static struct proc_children keystore2_perms = PROC_CHILDREN({
    PERM("add_auth"), PERM("change_password"), PERM("change_user"), PERM("clear_ns"), PERM("clear_uid"), PERM("delete_all_keys"), PERM("early_boot_ended"), PERM("get_attestation_key"), PERM("get_auth_token"), PERM("get_last_auth_time"), PERM("get_state"), PERM("list"), PERM("lock"), PERM("pull_metrics"), PERM("report_off_body"), PERM("reset"), PERM("unlock"),
});
static struct proc_children keystore2_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &keystore2_perms},
});
static struct proc_children keystore2_key_perms = PROC_CHILDREN({
    PERM("convert_storage_key_to_ephemeral"), PERM("delete"), PERM("gen_unique_id"), PERM("get_info"), PERM("grant"), PERM("manage_blob"), PERM("rebind"), PERM("req_forced_op"), PERM("update"), PERM("use"), PERM("use_dev_id"),
});
static struct proc_children keystore2_key_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &keystore2_key_perms},
});
static struct proc_children drmservice_perms = PROC_CHILDREN({
    PERM("consumeRights"), PERM("setPlaybackStatus"), PERM("openDecryptSession"), PERM("closeDecryptSession"), PERM("initializeDecryptUnit"), PERM("decrypt"), PERM("finalizeDecryptUnit"), PERM("pread"),
});
static struct proc_children drmservice_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &drmservice_perms},
});
static struct proc_children tee_service_perms = PROC_CHILDREN({
    PERM("use"),
});
static struct proc_children tee_service_class = PROC_CHILDREN({
    {"index", S_IFREG | 0444, .show = class_show},
    {"perms", S_IFDIR | 0555, .children = &tee_service_perms},
});
static struct proc_children class_children = PROC_CHILDREN({
    {"property_service", S_IFDIR | 0555, .children = &property_service_class},
    {"service_manager", S_IFDIR | 0555, .children = &service_manager_class},
    {"hwservice_manager", S_IFDIR | 0555, .children = &hwservice_manager_class},
    {"binder", S_IFDIR | 0555, .children = &binder_class},
    {"process", S_IFDIR | 0555, .children = &process_class},
    {"file", S_IFDIR | 0555, .children = &file_class},
    {"dir", S_IFDIR | 0555, .children = &dir_class},
    {"fd", S_IFDIR | 0555, .children = &fd_class},
    {"sock_file", S_IFDIR | 0555, .children = &sock_file_class},
    {"keystore2", S_IFDIR | 0555, .children = &keystore2_class},
    {"keystore2_key", S_IFDIR | 0555, .children = &keystore2_key_class},
    {"drmservice", S_IFDIR | 0555, .children = &drmservice_class},
    {"tee_service", S_IFDIR | 0555, .children = &tee_service_class},
});
static int class_show(struct proc_entry *entry, struct proc_data *buf) {
    for (size_t i = 0; i < class_children.count; i++)
        if (class_children.entries[i].children->entries == entry->meta) proc_printf(buf, "%zu", i + 1);
    return 0;
}

static int perm_show(struct proc_entry *entry, struct proc_data *buf) {
    for (size_t i = 0; i < class_children.count; i++) {
        struct proc_children *perms = class_children.entries[i].children->entries[1].children;
        if (entry->meta >= perms->entries && entry->meta < perms->entries + perms->count)
            proc_printf(buf, "%d", (int) (entry->meta - perms->entries) + 1);
    }
    return 0;
}

// Programs map this to see when the policy or the mode changes: never.
static int status_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static const struct { uint32_t version, sequence, enforcing, policyload, deny_unknown; } status = {.version = 1};
    proc_buf_append(buf, &status, sizeof status);
    return 0;
}

static struct proc_children selinux_children = PROC_CHILDREN({
    {"access", S_IFREG | 0666, .show = answer_show, .pwrite = access_write, .question = true},
    {"checkreqprot", S_IFREG | 0644, .show = zero_show, .pwrite = ignore_write},
    {"class", S_IFDIR | 0555, .children = &class_children},
    {"context", S_IFREG | 0666, .show = answer_show, .pwrite = context_write, .question = true},
    {"create", S_IFREG | 0666, .show = answer_show, .pwrite = create_write, .question = true},
    {"deny_unknown", S_IFREG | 0444, .show = zero_show},
    {"enforce", S_IFREG | 0644, .show = zero_show, .pwrite = ignore_write},
    {"load", S_IFREG | 0600, .show = zero_show, .pwrite = ignore_write},
    {"mls", S_IFREG | 0444, .show = one_show},
    {"null", S_IFREG | 0666, .show = zero_show, .pwrite = ignore_write},
    {"policyvers", S_IFREG | 0444, .show = version_show},
    {"reject_unknown", S_IFREG | 0444, .show = zero_show},
    {"status", S_IFREG | 0444, .show = status_show, .mappable = true},
});
struct proc_dir_entry selinux_root = {NULL, S_IFDIR, .children = &selinux_children};
