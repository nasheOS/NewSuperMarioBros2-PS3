// Portado de runtime/src/hle/service.cpp do Clockwork (MIT, (c) 2026 watchmakerers).
#include "service.h"
#include "../core/log.h"
#include "../core/diag.h"
#include "../core/os.h"

#include <algorithm>
#include <map>
#include <set>

namespace hle {

std::shared_ptr<Service> make_srv();
std::shared_ptr<Service> make_errf();
void register_apt();
void register_fs();
void register_system();
void register_gsp();
void register_dsp();

namespace {
struct IpcStat {
    uint32_t n;
    uint64_t ns, max;
    IpcStat() : n(0), ns(0), max(0) {}
};
std::map<std::pair<std::string, uint32_t>, IpcStat> &ipc_stats() {
    static std::map<std::pair<std::string, uint32_t>, IpcStat> m;
    return m;
}

struct Placeholder : Service {
    explicit Placeholder(const std::string &n) : Service(n) {}
    void handle(Request &req) override { unimplemented(*this, req); }
};

std::map<std::string, std::shared_ptr<Service> > &instances() {
    static std::map<std::string, std::shared_ptr<Service> > i;
    return i;
}

void register_all() {
    static bool done = false;
    if (done) return;
    done = true;
    register_service("srv:", make_srv());
    register_apt();
    register_fs();
    register_system();
    register_gsp();
    register_dsp();
}
}  // namespace

const Settings &settings() {
    static Settings s;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::vector<uint8_t> raw;
        if (os::read_file(os::join(os::data_dir(), "nsmb2.ini"), raw)) {
            std::string text(raw.begin(), raw.end());
            size_t at = 0;
            while (at < text.size()) {
                size_t end = text.find('\n', at);
                std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
                at = end == std::string::npos ? text.size() : end + 1;
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string key = line.substr(0, eq);
                int value = atoi(line.c_str() + eq + 1);
                if (key == "language") s.language = value;
                else if (key == "volume") s.volume = clampv(value, 0, 100);
                else if (key == "renderer") s.renderer = value ? 1 : 0;
                else if (key == "escala") s.scale = clampv(value, 1, 3);
                else if (key == "gpu_paralela") s.parallel = value ? 1 : 0;
            }
        }
#if !defined(_XBOX)
        const char *r = getenv("NSMB2_RENDERER");
        if (r) s.renderer = strcmp(r, "soft") == 0 ? 0 : 1;
        const char *k = getenv("NSMB2_SCALE");
        if (k) s.scale = clampv(atoi(k), 1, 3);
        const char *par = getenv("NSMB2_GPU_PARALLEL");
        if (par) s.parallel = atoi(par) ? 1 : 0;
#endif
        LOG("opcoes: idioma %d, volume %d, desenho %s, escala %d, gpu_paralela %d", s.language, s.volume,
            s.renderer ? "GPU" : "software", s.scale, s.parallel);
    }
    return s;
}

const ConsoleIdentity &console_identity() {
    static ConsoleIdentity id;
    static bool done = false;
    if (!done) {
        done = true;
        int l = settings().language;
        bool supported = (l >= 1 && l <= 5) || (l >= 8 && l <= 10);
        id.region = 2;
        id.language = uint8_t(supported ? l : 1);
        switch (id.language) {  // um pais europeu onde o idioma e falado (Clockwork + patch do NSMB2)
        case 2: id.country = 77; break;
        case 3: id.country = 78; break;
        case 4: id.country = 83; break;
        case 5: id.country = 105; break;
        case 8: id.country = 94; break;
        case 9: id.country = 98; break;
        case 10: id.country = 100; break;
        default: id.country = 110; break;
        }
    }
    return id;
}

void unimplemented(const Service &s, const Request &req) {
    char args[128] = {0};
    int n = 0;
    for (uint32_t i = 0; i < std::min<uint32_t>(req.normal_count(), 6); i++)
        n += _snprintf(args + n, sizeof(args) - n - 1, " %08x", req.arg(int(i)));
    fatal("servico %s: comando %#06x (cabecalho %08x) nao implementado; args:%s (lr=%08x)", s.name.c_str(), req.id(),
          req.header(), args, req.ctx->r[14]);
}

std::shared_ptr<Service> find_port(const std::string &name) {
    if (name == "srv:") return get_service("srv:");
    if (name == "err:f") {
        static std::shared_ptr<Service> errf = make_errf();
        return errf;
    }
    return std::shared_ptr<Service>();
}

void register_service(const char *name, const std::shared_ptr<Service> &service) { instances()[name] = service; }

std::shared_ptr<Service> get_service(const std::string &name) {
    register_all();
    std::shared_ptr<Service> &inst = instances()[name];
    if (!inst) {
        LOG("servico %s sem implementacao; qualquer chamada para ele vai parar o jogo", name.c_str());
        inst = std::make_shared<Placeholder>(name);
    }
    return inst;
}

void Request::push_static_buffer(Response &r, uint32_t id, const void *data, uint32_t size) {
    uint32_t dest = mem::read32(ctx->tls + 0x180 + id * 8 + 4);
    if (size) memcpy(mem::ptr(dest), data, size);
    r.push((size << 14) | (id << 10) | 2);
    r.push(dest);
}

void handle_request(os::Lock &lk, Ctx *ctx, Service &service) {
    Request req;
    req.cmd_addr = ctx->tls + 0x80;
    req.ctx = ctx;
    req.lock = &lk;
    for (int i = 0; i < 64; i++) req.in[i] = mem::read32(req.cmd_addr + 4 * i);
    LOG_IPC("%s cmd %#06x (cabecalho %08x)", service.name.c_str(), req.id(), req.header());
    uint32_t id = req.id();
    static std::set<std::string> names;  // o perfil le a marca sem trava: o nome precisa durar mais que o servico
    diag::set(names.insert("servico " + service.name).first->c_str(), id);
    uint64_t t0 = os::now_ns();
    service.handle(req);
    uint64_t ns = os::now_ns() - t0;
    diag::set("svc", 0x32);
    IpcStat &s = ipc_stats()[std::make_pair(service.name, id)];
    s.n++, s.ns += ns;
    if (ns > s.max) s.max = ns;
}

uint64_t fs_read_bytes = 0, fs_read_ns = 0, fs_reads = 0;

// teste 08: o tempo que cada comando de servico passa no host (inclui esperas dentro do servico), os 8 maiores
void report_ipc(double seconds) {
    std::map<std::pair<std::string, uint32_t>, IpcStat> &m = ipc_stats();
    std::vector<std::pair<uint64_t, std::pair<std::string, uint32_t> > > order;
    uint64_t total = 0, calls = 0;
    for (std::map<std::pair<std::string, uint32_t>, IpcStat>::iterator it = m.begin(); it != m.end(); ++it) {
        order.push_back(std::make_pair(it->second.ns, it->first));
        total += it->second.ns, calls += it->second.n;
    }
    std::sort(order.rbegin(), order.rend());
    std::string line;
    for (size_t i = 0; i < order.size() && i < 8; i++) {
        const IpcStat &s = m[order[i].second];
        char b[128];
        _snprintf(b, sizeof(b), " | %s %04x: %u/s %.1f ms/s (maior %.1f ms)", order[i].second.first.c_str(),
                  order[i].second.second, unsigned(s.n / seconds), s.ns / 1e6 / seconds, s.max / 1e6);
        b[sizeof(b) - 1] = 0;
        line += b;
    }
    LOG("servicos: %u chamadas/s, %.1f ms/s no host%s", unsigned(calls / seconds), total / 1e6 / seconds, line.c_str());
    if (fs_reads)
        LOG("arquivos: %u leituras/s, %.0f KB/s, %.1f ms/s lendo", unsigned(fs_reads / seconds),
            fs_read_bytes / 1024.0 / seconds, fs_read_ns / 1e6 / seconds);
    fs_reads = fs_read_bytes = fs_read_ns = 0;
    m.clear();
}

}  // namespace hle
