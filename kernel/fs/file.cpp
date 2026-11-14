#include "fs/file.h"
#include "mm/mm.h"

namespace fs {

File* file_new(const FileOps* ops, void* priv, uint32_t flags, uint32_t type) {
    File* f = (File*)mm::kcalloc(1, sizeof(File));
    if (!f) return nullptr;
    f->refs = 1;
    f->ops = ops;
    f->priv = priv;
    f->flags = flags;
    f->type = type;
    return f;
}

void file_ref(File* f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_ACQ_REL); }

void file_unref(File* f) {
    if (!f) return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (f->ops->close) f->ops->close(f);
        mm::kfree(f);
    }
}

} // namespace fs
