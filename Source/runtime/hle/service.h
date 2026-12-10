#pragma once
// Servicos do 3DS em HLE. Portado de runtime/src/hle/service.h do Clockwork (MIT, (c) 2026 watchmakerers).
// Diferenca para o Xbox 360: o buffer de comando vive na memoria do convidado (TLS + 0x80, little-endian), entao
// as respostas sao gravadas por endereco com os acessores little-endian, nunca por ponteiro do host.
#include "../core/base.h"
#include "../core/mem.h"
#include "../kernel/kernel.h"

namespace hle {

struct Request {
    uint32_t cmd_addr;
    Ctx *ctx;
    os::Lock *lock;
    uint32_t in[64];  // as palavras que o jogo escreveu (as respostas sobrescrevem o buffer)

    uint16_t id() const { return uint16_t(in[0] >> 16); }
    uint32_t header() const { return in[0]; }
    uint32_t normal_count() const { return (in[0] >> 6) & 0x3F; }
    uint32_t arg(int i) const { return in[1 + i]; }

    struct Response {
        uint32_t addr;
        int pos;
        void push(uint32_t v) {
            mem::write32(addr + 4 * pos, v);
            pos++;
        }
        void push64(uint64_t v) {
            push(uint32_t(v));
            push(uint32_t(v >> 32));
        }
        // handles copiados (o servico mantem a referencia) a menos que `move`
        void push_handles(const kernel::Handle *hs, int n, bool move) {
            push((uint32_t(n - 1) << 26) | (move ? 0x10 : 0));
            for (int i = 0; i < n; i++) push(hs[i]);
        }
        void push_handle(kernel::Handle h, bool move = false) { push_handles(&h, 1, move); }
        void push_handle2(kernel::Handle a, kernel::Handle b, bool move = false) {
            kernel::Handle hs[2] = {a, b};
            push_handles(hs, 2, move);
        }
    };
    // copia `size` bytes para o buffer estatico `id` que o jogo registrou (pares em TLS + 0x180)
    void push_static_buffer(Response &r, uint32_t id, const void *data, uint32_t size);

    Response reply(uint32_t normals, uint32_t translates, uint32_t result = kernel::RESULT_OK) {
        mem::write32(cmd_addr, (uint32_t(id()) << 16) | (normals << 6) | translates);
        Response r;
        r.addr = cmd_addr;
        r.pos = 1;
        r.push(result);
        return r;
    }
};

struct Service : std::enable_shared_from_this<Service> {
    std::string name;
    explicit Service(const std::string &n) : name(n) {}
    virtual ~Service() {}
    virtual void handle(Request &req) = 0;
};

// o que o console diz de si: regiao europeia, idioma escolhido nas opcoes do port
struct ConsoleIdentity {
    uint8_t region;    // 2 = EUR
    uint8_t country;   // codigo do bloco de pais
    uint8_t language;  // 1 en, 2 fr, 3 de, 4 it, 5 es, 8 nl, 9 pt, 10 ru
};
const ConsoleIdentity &console_identity();

NORETURN void unimplemented(const Service &s, const Request &req);
std::shared_ptr<Service> find_port(const std::string &name);
void register_service(const char *name, const std::shared_ptr<Service> &service);
std::shared_ptr<Service> get_service(const std::string &name);
void handle_request(os::Lock &lk, Ctx *ctx, Service &service);
void report_ipc(double seconds);       // com a trava do kernel: servicos que mais tomaram tempo do host
extern uint64_t fs_read_bytes, fs_read_ns, fs_reads;  // leituras de arquivo (romfs e save) desde o ultimo relatorio

// opcoes do port (nsmb2.ini na pasta de dados)
struct Settings {
    int language;  // 9 = portugues
    int volume;    // 0-100
    int renderer;  // 1 = GPU (padrao), 0 = software
    int scale;     // Teste 17: resolucao interna das telas na GPU (1 = a do 3DS, 2 = 800x480, 3 = 1200x720)
    int parallel;  // Teste 18: fila GX numa thread propria, junto do codigo do jogo (1, padrao) ou dentro da chamada (0)
    Settings() : language(9), volume(80), renderer(1), scale(2), parallel(1) {}
};
const Settings &settings();

}  // namespace hle
