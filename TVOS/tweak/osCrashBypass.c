//
//  osCrashBypass.c  — tvOS dylib
//
//  Fixes: EplayerXTV launch crash
//    NSPersistentCloudKitContainer -> PFCloudKitSetupAssistant
//    -> PFCloudKitContainerProvider containerWithIdentifier:options:
//    -> os_crash()  (x16 == _os_crash, EXC_BREAKPOINT)
//  Cause: self-signed entitlement lacks com.apple.developer.icloud-*.
//
//  Two independent layers:
//    A. interpose os_crash()  -> process survives any CoreData assertion
//    B. swizzle -[PFCloudKitContainerProvider containerWithIdentifier:options:]
//       -> returns nil, CoreData downgrades to local-only store
//
//  Layer B needs CoreData to be loaded. We therefore retry the swizzle from a
//  background thread until the class shows up, and also every time we detect
//  a call into the provider (via a trampoline-independent polling loop).
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <mach/mach.h>
#include <mach/vm_page_size.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>

#define LOG(fmt, ...) fprintf(stderr, "[ocb] " fmt "\n", ##__VA_ARGS__)

static void *g_os_crash_addr = NULL;
static volatile int g_container_hooked = 0;

/* ---------------- A. os_crash replacement ---------------- */
static void ocb_os_crash(const char *msg) {
    LOG("os_crash(\"%s\") swallowed", msg ? msg : "(null)");
    /* just return; the caller assumed no-return, but letting it continue is
       far better than dying at launch. */
}

/* ---------------- B. method swizzle ---------------- */
static id ocb_containerWithIdentifier(id self, SEL _cmd, id identifier, id options) {
    const char *name = "(nil)";
    if (identifier) {
        id desc = ((id (*)(id, SEL))objc_msgSend)(identifier, sel_registerName("description"));
        if (desc) {
            const char *u = ((const char *(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String"));
            if (u) name = u;
        }
    }
    LOG("PFCloudKitContainerProvider containerWithIdentifier:%s -> nil", name);
    return nil;
}

static int try_hook_container(void) {
    Class cls = objc_getClass("PFCloudKitContainerProvider");
    if (!cls) return 0;
    SEL sel = sel_registerName("containerWithIdentifier:options:");
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return 0;
    IMP cur = method_getImplementation(m);
    if (cur == (IMP)ocb_containerWithIdentifier) return 1;
    method_setImplementation(m, (IMP)ocb_containerWithIdentifier);
    LOG("hooked -[PFCloudKitContainerProvider containerWithIdentifier:options:]");
    return 1;
}

/* ---------------- os_crash GOT patcher ---------------- */
static void patch_os_crash_slots(void) {
    if (!g_os_crash_addr) g_os_crash_addr = dlsym(RTLD_DEFAULT, "os_crash");
    if (!g_os_crash_addr) { LOG("os_crash symbol not found"); return; }

    uint32_t count = _dyld_image_count();
    int patched = 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct mach_header_64 *hdr =
            (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (!hdr || hdr->magic != MH_MAGIC_64) continue;
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        const uint8_t *p = (const uint8_t *)(hdr + 1);
        for (uint32_t c = 0; c < hdr->ncmds; c++) {
            const struct load_command *lc = (const struct load_command *)p;
            if (lc->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
                int is_data = (strcmp(seg->segname, "__DATA_CONST") == 0 ||
                               strcmp(seg->segname, "__DATA") == 0 ||
                               strcmp(seg->segname, "__AUTH_CONST") == 0);
                if (is_data) {
                    const struct section_64 *s = (const struct section_64 *)(seg + 1);
                    for (uint32_t k = 0; k < seg->nsects; k++, s++) {
                        if (strncmp(s->sectname, "__got", 5) != 0 &&
                            strncmp(s->sectname, "__auth_got", 10) != 0 &&
                            strncmp(s->sectname, "__la_symbol_ptr", 15) != 0) continue;
                        uintptr_t *slot = (uintptr_t *)(s->addr + slide);
                        size_t n = s->size / sizeof(uintptr_t);
                        for (size_t j = 0; j < n; j++) {
                            if ((void *)slot[j] != g_os_crash_addr) continue;
                            vm_address_t page = (vm_address_t)&slot[j] & ~(vm_page_size - 1);
                            if (vm_protect(mach_task_self(), page, vm_page_size, 0,
                                           VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
                                continue;
                            slot[j] = (uintptr_t)ocb_os_crash;
                            vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ);
                            patched++;
                        }
                    }
                }
            }
            p += lc->cmdsize;
        }
    }
    LOG("patched %d os_crash slot(s)", patched);
}

/* ---------------- retry thread for CoreData ---------------- */
static void *hook_retry_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 400; i++) {          /* up to ~40s */
        if (!g_container_hooked && try_hook_container()) {
            g_container_hooked = 1;
            break;
        }
        usleep(100 * 1000);
    }
    return NULL;
}

__attribute__((constructor))
static void ocb_init(void) {
    LOG("loaded");
    patch_os_crash_slots();          /* earliest possible: catches abort */
    try_hook_container();            /* may already be loaded */
    pthread_t th;
    pthread_create(&th, NULL, hook_retry_thread, NULL);
    pthread_detach(th);
    LOG("init done");
}
