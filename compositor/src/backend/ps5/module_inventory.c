/* Log the PS5 rtld's actual loaded modules, including RTLD_LOCAL libraries.
 * The handle layout is pinned by the SDKv0.44 crt/rtld.h ABI. */
#include "ps5log.h"
#include <dlfcn.h>
#include <elf.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct module;
struct link { struct module *module; struct link *next, *previous; };
struct module {
    void (*operations[7])(void); char path[1024]; void *base; unsigned long size;
    int references; struct module *parent; struct link *first, *last;
};
_Static_assert(offsetof(struct module, base) == 1080, "SDKv0.44 rtld base");
_Static_assert(offsetof(struct module, first) == 1112, "SDKv0.44 rtld dependencies");

static int module_build_id(const struct module *module, char out[65])
{
    if (module->size < sizeof(Elf64_Ehdr)) return -1;
    const unsigned char *base = module->base;
    Elf64_Ehdr eh;
    memcpy(&eh,base,sizeof(eh));
    if (memcmp(eh.e_ident,ELFMAG,SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64 ||
            eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum > 128 ||
            eh.e_phoff > module->size ||
            (size_t)eh.e_phnum > (module->size - eh.e_phoff) / sizeof(Elf64_Phdr)) return -1;
    for (size_t i=0;i<eh.e_phnum;++i) {
        Elf64_Phdr ph;
        memcpy(&ph,base+eh.e_phoff+i*sizeof(ph),sizeof(ph));
        if (ph.p_type != PT_NOTE || !ph.p_memsz || ph.p_memsz > 1048576 ||
                ph.p_vaddr > module->size || ph.p_memsz > module->size-ph.p_vaddr) continue;
        const unsigned char *cursor=base+ph.p_vaddr;
        size_t left=(size_t)ph.p_memsz;
        while (left >= sizeof(Elf64_Nhdr)) {
            Elf64_Nhdr note;
            memcpy(&note,cursor,sizeof(note));
            size_t namesz=((size_t)note.n_namesz+3) & ~(size_t)3;
            size_t descsz=((size_t)note.n_descsz+3) & ~(size_t)3;
            if (namesz > left-sizeof(note) || descsz > left-sizeof(note)-namesz) break;
            const unsigned char *name=cursor+sizeof(note);
            const unsigned char *digest=name+namesz;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                    !memcmp(name,"GNU",4) && note.n_descsz && note.n_descsz <= 32) {
                static const char digits[]="0123456789abcdef";
                for (size_t j=0;j<note.n_descsz;++j) {
                    out[2*j]=digits[digest[j]>>4];
                    out[2*j+1]=digits[digest[j]&15];
                }
                out[note.n_descsz*2]=0;
                return 0;
            }
            size_t step=sizeof(note)+namesz+descsz;
            cursor+=step;
            left-=step;
        }
    }
    return -1;
}

struct inventory { void *seen[128]; size_t count; };
static void visit(const struct module *module, struct inventory *inventory)
{
    if (!module) return;
    for (size_t i=0;i<inventory->count;++i) if (inventory->seen[i]==module->base) return;
    if (inventory->count == 128) return;
    inventory->seen[inventory->count++]=module->base;
    char build_id[65]="unavailable";
    module_build_id(module,build_id);
    ps5log("loaded module path=%.700s base=%p size=%#lx build_id=%s",
            module->path,module->base,module->size,build_id);
    for (const struct link *link=module->first;link;link=link->next)
        visit(link->module,inventory);
}

void ps5_modules_log(void *driver)
{
    struct inventory inventory={0};
    const struct module *root=dlopen(NULL,RTLD_NOW);
    if (root) visit(root,&inventory);
    if (driver) visit(driver,&inventory);
    ps5log("loaded module inventory count=%zu",inventory.count);
}
