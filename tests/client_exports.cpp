// Dynamic-import audit: include preparation, both render paths, and teardown.
#include "rt_client.hpp"
#include <fcntl.h>
#include <new>
#include <sys/mman.h>

extern "C" WsgArena* map_client(const char* path) {
    const int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return nullptr;
    void* p = MAP_FAILED;
    if (lseek(fd, 0, SEEK_END) == sizeof(WsgArena))
        p = mmap(nullptr, sizeof(WsgArena), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    auto* arena = static_cast<WsgArena*>(p);
    if (wsg_compatible(&arena->header)) return arena;
    munmap(p, sizeof(WsgArena));
    return nullptr;
}
extern "C" RtClient* prepare(void* storage, WsgArena* arena, unsigned mode, unsigned backend) {
    return new (storage) RtClient(arena, mode, backend);
}
extern "C" void tick(RtClient* c, uint64_t now, bool bypass) {
    c->tick(now);
    c->suspend(bypass, RtClient::Pause::Bypass);
}
extern "C" bool post(RtClient* c, const float* x, uint64_t seq, uint64_t deadline) {
    return c->post(x, seq, deadline);
}
extern "C" bool receive(RtClient* c, WsgReply* r) { return c->receive(*r); }
extern "C" void render(RtClient* c, float* x, unsigned n) { c->render(x, n); }
extern "C" bool stream(RtClient* c, float* x, unsigned n, uint64_t deadline) {
    return c->stream(x, x, n, deadline);
}
extern "C" void release(RtClient* c) { c->release(); }
