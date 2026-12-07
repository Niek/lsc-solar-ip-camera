/* Keep the stock Anyka media pipeline awake for the current boot, or with
 * --release hand sleep back to the stock monitor. */
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define APP_BOOT "/moobox/bin/app_boot"
#define GUARD_COUNT 3

_Static_assert(sizeof(long) == sizeof(uint32_t), "requires 32-bit ptrace words");

struct text_segment {
    const uint8_t *bytes;
    uint32_t address;
    size_t size;
};

struct guard {
    const char *name;
    uint32_t address;
    uint32_t stock;
    uint32_t awake;
};

static bool executable_segment(const uint8_t *file, size_t size, struct text_segment *segment)
{
    Elf32_Ehdr header;
    if (size < sizeof(header)) {
        return false;
    }
    memcpy(&header, file, sizeof(header));
    if (memcmp(header.e_ident, "\177ELF\1\1\1", 7) != 0 || header.e_type != ET_EXEC ||
        header.e_machine != EM_ARM || header.e_phentsize != sizeof(Elf32_Phdr) ||
        header.e_phoff > size || header.e_phnum > (size - header.e_phoff) / sizeof(Elf32_Phdr)) {
        return false;
    }
    for (size_t i = 0; i < header.e_phnum; i++) {
        Elf32_Phdr program;
        memcpy(&program, file + header.e_phoff + i * sizeof(program), sizeof(program));
        if (program.p_type != PT_LOAD || !(program.p_flags & PF_X)) {
            continue;
        }
        if (segment->bytes || program.p_vaddr % 4 || program.p_filesz < 4 ||
            program.p_offset > size || program.p_filesz > size - program.p_offset ||
            program.p_filesz > UINT32_MAX - program.p_vaddr) {
            return false;
        }
        *segment = (struct text_segment){file + program.p_offset, program.p_vaddr, program.p_filesz};
    }
    return segment->bytes != NULL;
}

static uint32_t text_word(const struct text_segment *text, uint32_t address)
{
    uint32_t word = 0;
    if (address >= text->address && address - text->address <= text->size - sizeof(word)) {
        memcpy(&word, text->bytes + (address - text->address), sizeof(word));
    }
    return word;
}

static uint32_t log_reference(const struct text_segment *text, const char *message)
{
    size_t length = strlen(message) + 1;
    const uint8_t *string = memmem(text->bytes, text->size, message, length);
    if (!string) {
        return 0;
    }
    size_t offset = (size_t)(string - text->bytes);
    if (memmem(string + 1, text->size - offset - 1, message, length)) {
        return 0;
    }
    uint32_t target = text->address + offset;
    uint32_t reference = 0;
    for (size_t i = 0; i <= text->size - 4; i += 4) {
        uint32_t address = text->address + i;
        uint32_t instruction = text_word(text, address);
        /* ARM LDR r3, [pc, +/- immediate], for the log format argument. */
        if ((instruction & 0xff7ff000) != 0xe51f3000) {
            continue;
        }
        uint32_t distance = instruction & 0xfff;
        uint32_t literal = address + 8 + ((instruction & 0x00800000) ? distance : -distance);
        if (text_word(text, literal) == target) {
            if (reference) {
                return 0;
            }
            reference = address;
        }
    }
    return reference;
}

static uint32_t branch_target(const struct text_segment *text, uint32_t address, uint32_t opcode)
{
    uint32_t instruction = text_word(text, address);
    if (instruction >> 24 != opcode) {
        return 0;
    }
    uint32_t displacement = (instruction & 0x00ffffff) << 2;
    if (displacement & 0x02000000) {
        displacement |= 0xfc000000;
    }
    return address + 8 + displacement;
}

static uint32_t log_call(const struct text_segment *text, uint32_t reference)
{
    for (uint32_t offset = 4; offset < 32; offset += 4) {
        uint32_t address = reference + offset;
        uint32_t instruction = text_word(text, address);
        if (instruction >> 24 == 0xeb) {
            return address;
        }
        if ((instruction & 0x0e000000) == 0x0a000000) {
            break;
        }
    }
    return 0;
}

static bool locate_guards(const struct text_segment *text, struct guard guards[GUARD_COUNT])
{
    uint32_t start = log_reference(text, "start _Monitor_Thread.\n");
    uint32_t mqtt = log_reference(text, "tuya mqtt online timeout>%d, deepsleep.\n");
    uint32_t cap = log_reference(text, "live > 10min, force sleep\n");
    uint32_t idle = log_reference(text, "start mo_sys_sleep\n");
    uint32_t deep = log_reference(text, "mo_sys_deepsleep.\n");
    if (!start || !idle || !deep || mqtt <= start || mqtt - start >= 512 ||
        cap <= mqtt || cap - mqtt >= 256) {
        return false;
    }
    uint32_t logger = branch_target(text, log_call(text, start), 0xeb);
    uint32_t mqtt_log = log_call(text, mqtt);
    uint32_t cap_log = log_call(text, cap);
    if (!logger || branch_target(text, mqtt_log, 0xeb) != logger ||
        branch_target(text, cap_log, 0xeb) != logger) {
        return false;
    }

    /* Verify both shutdown targets and that each bypass returns to the monitor. */
    uint32_t loop = branch_target(text, mqtt - 4, 0x3a);
    uint32_t deep_sleep = branch_target(text, mqtt_log + 4, 0xeb);
    if (loop <= start || loop >= mqtt - 4 || branch_target(text, mqtt_log + 8, 0xea) != loop ||
        !deep_sleep || deep < deep_sleep || deep - deep_sleep >= 96 ||
        branch_target(text, log_call(text, deep), 0xeb) != logger) {
        return false;
    }
    uint32_t next_check = branch_target(text, cap - 4, 0x9a);
    uint32_t idle_call = branch_target(text, cap_log + 4, 0xea);
    uint32_t idle_sleep = branch_target(text, idle_call, 0xeb);
    if (next_check <= cap_log || idle_call <= next_check || idle_call - next_check >= 256 ||
        !idle_sleep || idle < idle_sleep || idle - idle_sleep >= 96 ||
        branch_target(text, log_call(text, idle), 0xeb) != logger ||
        branch_target(text, idle_call - 4, 0xba) != idle_call + 4 ||
        branch_target(text, idle_call + 12, 0xea) != loop) {
        return false;
    }

    const char *names[] = {"MQTT timeout", "uptime cap", "idle timeout"};
    uint32_t sites[] = {mqtt - 4, cap - 4, idle_call - 4};
    for (size_t i = 0; i < GUARD_COUNT; i++) {
        uint32_t stock = text_word(text, sites[i]);
        guards[i] = (struct guard){names[i], sites[i], stock, (stock & 0x0fffffff) | 0xe0000000};
    }
    return true;
}

static bool inspect_executable(int fd, const struct stat *info, struct guard guards[GUARD_COUNT])
{
    if (info->st_size <= 0 || (uintmax_t)info->st_size > SIZE_MAX) {
        return false;
    }
    size_t size = (size_t)info->st_size;
    const uint8_t *file = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (file == MAP_FAILED) {
        perror("mmap app_boot");
        return false;
    }
    struct text_segment segment = {0};
    bool found = executable_segment(file, size, &segment) && locate_guards(&segment, guards);
    munmap((void *)file, size);
    return found;
}

static void executable_path(char path[64], pid_t pid)
{
    snprintf(path, 64, "/proc/%ld/exe", (long)pid);
}

static pid_t find_process(void)
{
    DIR *proc = opendir("/proc");
    if (!proc) {
        perror("open /proc");
        return -1;
    }
    pid_t pid = 0;
    struct dirent *entry;
    while ((entry = readdir(proc))) {
        char *end;
        long number = strtol(entry->d_name, &end, 10);
        if (*end || number <= 1 || number > INT_MAX) {
            continue;
        }
        char path[64];
        char target[sizeof(APP_BOOT)];
        executable_path(path, (pid_t)number);
        ssize_t length = readlink(path, target, sizeof(target));
        if (length != (ssize_t)(sizeof(APP_BOOT) - 1) || memcmp(target, APP_BOOT, length) != 0) {
            continue;
        }
        /* Other stock commands also use app_boot as a multicall executable. */
        snprintf(path, sizeof(path), "/proc/%ld/comm", number);
        FILE *comm = fopen(path, "r");
        if (!comm) {
            continue;
        }
        char name[32];
        bool matches = fgets(name, sizeof(name), comm) && strcmp(name, "app_boot\n") == 0;
        fclose(comm);
        if (!matches) {
            continue;
        }
        if (pid) {
            fprintf(stderr, "More than one stock app_boot is running\n");
            pid = -1;
            break;
        }
        pid = (pid_t)number;
    }
    closedir(proc);
    return pid;
}

static bool read_instruction(pid_t pid, const struct guard *guard, uint32_t *value)
{
    errno = 0;
    long word = ptrace(PTRACE_PEEKTEXT, pid, (void *)(uintptr_t)guard->address, NULL);
    if (word == -1 && errno != 0) {
        perror(guard->name);
        return false;
    }
    *value = (uint32_t)word;
    return true;
}

static bool write_instruction(pid_t pid, const struct guard *guard, uint32_t value)
{
    if (ptrace(PTRACE_POKETEXT, pid, (void *)(uintptr_t)guard->address, (void *)(uintptr_t)value) == -1) {
        perror(guard->name);
        return false;
    }
    uint32_t actual;
    return read_instruction(pid, guard, &actual) && actual == value;
}

static bool apply_guards(pid_t pid, const struct guard guards[GUARD_COUNT], bool release)
{
    bool all_stock = true;
    bool all_awake = true;
    for (size_t i = 0; i < GUARD_COUNT; i++) {
        uint32_t word;
        if (!read_instruction(pid, &guards[i], &word)) {
            return false;
        }
        all_stock &= word == guards[i].stock;
        all_awake &= word == guards[i].awake;
    }
    if (release ? all_stock : all_awake) {
        puts(release ? "Stock sleep guards already active" : "Keep-awake already active");
        return true;
    }
    if (!(release ? all_awake : all_stock)) {
        fprintf(stderr, "Live instructions do not match the %s sleep guards\n", release ? "keep-awake" : "stock");
        return false;
    }
    for (size_t i = 0; i < GUARD_COUNT; i++) {
        const struct guard *guard = &guards[i];
        if (!write_instruction(pid, guard, release ? guard->stock : guard->awake)) {
            fprintf(stderr, "Could not verify %s change; restoring previous instructions\n", guard->name);
            for (size_t count = i + 1; count > 0; count--) {
                guard = &guards[count - 1];
                if (!write_instruction(pid, guard, release ? guard->awake : guard->stock)) {
                    fprintf(stderr, "Could not restore %s\n", guard->name);
                }
            }
            return false;
        }
    }
    puts(release ? "Verified all three stock app_boot sleep guards in RAM"
                 : "Verified all three app_boot keep-awake guards in RAM");
    return true;
}

static bool patch_process(pid_t pid, const char *path, const struct stat *expected,
                          const struct guard guards[GUARD_COUNT], bool release)
{
    if (ptrace(PTRACE_ATTACH, pid, NULL, NULL) == -1) {
        perror("attach app_boot");
        return false;
    }
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited == -1 && errno == EINTR);
    bool applied = false;
    struct stat current;
    if (waited != pid || !WIFSTOPPED(status) || stat(path, &current) == -1 ||
        current.st_dev != expected->st_dev || current.st_ino != expected->st_ino) {
        fprintf(stderr, "Could not verify the stopped app_boot process\n");
    } else {
        applied = apply_guards(pid, guards, release);
    }
    if (ptrace(PTRACE_DETACH, pid, NULL, NULL) == -1) {
        perror("detach app_boot");
        return false;
    }
    return applied;
}

int main(int argc, char **argv)
{
    bool check = argc == 3 && strcmp(argv[1], "--check") == 0;
    bool release = argc == 2 && strcmp(argv[1], "--release") == 0;
    if (argc != 1 && !check && !release) {
        fprintf(stderr, "Usage: %s [--release | --check app_boot]\n", argv[0]);
        return 2;
    }
    pid_t pid = 0;
    char path[64];
    const char *executable = check ? argv[2] : path;
    if (!check) {
        pid = find_process();
        if (pid <= 0) {
            if (!pid) {
                fprintf(stderr, "No stock app_boot process found\n");
            }
            return 1;
        }
        executable_path(path, pid);
    }
    int fd = open(executable, O_RDONLY);
    if (fd == -1) {
        perror("open app_boot");
        return 1;
    }
    struct stat info;
    struct guard guards[GUARD_COUNT];
    bool found = fstat(fd, &info) == 0 && inspect_executable(fd, &info, guards);
    close(fd);
    if (!found) {
        fprintf(stderr, "Unrecognized app_boot sleep monitor layout\n");
        return 1;
    }
    for (size_t i = 0; i < GUARD_COUNT; i++) {
        printf("%s guard at %#" PRIx32 "\n", guards[i].name, guards[i].address);
    }
    return check || patch_process(pid, path, &info, guards, release) ? 0 : 1;
}
