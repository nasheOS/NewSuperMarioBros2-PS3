// srv:, err:f e APT. Portados de runtime/src/hle/{srv,err,apt}.cpp do Clockwork (MIT, (c) 2026 watchmakerers) com
// os patches do NSMB2 Recompiled (MIT, Okxmir: tools/prepare_runtime.py applets(), src/shared_font.cpp):
// applet de erro dispensado (fluxo offline do SpotPass) e fonte compartilhada mapeada e relocada.
#include "service.h"
#include "../core/dump.h"
#include "../core/log.h"
#include "../core/os.h"

namespace hle {
namespace {

// ---- srv: ----
struct Srv : Service {
    std::shared_ptr<kernel::Semaphore> notification;
    Srv() : Service("srv:"), notification(std::make_shared<kernel::Semaphore>(0, 64)) {}

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001:
            req.reply(1, 0);
            break;
        case 0x0002: {
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(notification));
            break;
        }
        case 0x0005: {  // GetServiceHandle(nome[8], tamanho, flags)
            char name[9] = {0};
            for (int i = 0; i < 8; i++) name[i] = char((req.in[1 + i / 4] >> (8 * (i % 4))) & 0xFF);
            name[std::min<uint32_t>(req.arg(2), 8)] = 0;
            std::shared_ptr<Service> service = get_service(name);
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(std::make_shared<kernel::Session>(service)), true);
            LOG_IPC("srv: GetServiceHandle(\"%s\")", name);
            break;
        }
        case 0x0009:
        case 0x000A:
            req.reply(1, 0);
            break;
        case 0x000B: {
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- err:f ----
struct ErrF : Service {
    ErrF() : Service("err:f") {}
    void handle(Request &req) override {
        if (req.id() != 0x0001) unimplemented(*this, req);
        const uint32_t *w = req.in + 1;
        uint8_t type = uint8_t(w[0] & 0xFF);
        static const char *types[] = {"generico", "corrompido", "cartao removido", "excecao", "falha de resultado", "logado"};
        const char *name = type < 6 ? types[type] : "desconhecido";
        if (type == 3)
            fatal("o jogo informou erro fatal %s: excecao tipo %u em pc=%08x (lr=%08x sp=%08x)", name, w[8] & 0xFF,
                  w[11 + 15], w[11 + 14], w[11 + 13]);
        // patch do NSMB2: o resultado vem logo depois da palavra de tipo/revisao
        fatal("o jogo informou erro fatal %s: resultado %08x em pc=%08x (titulo %08x%08x)", name, w[1], w[2], w[6], w[5]);
    }
};

// ---- fonte compartilhada (src/shared_font.cpp do NSMB2 Recompiled) ----
const uint32_t FONT_ADDRESS = mem::LINEAR_BASE + 0x05000000;
const uint32_t FONT_PREFIX = 0x80;

void relocate(std::vector<uint8_t> &data, size_t at) {
    uint32_t offset = le32(&data[at]);
    if (!offset) return;
    if (offset >= data.size()) fatal("fonte compartilhada: ponteiro em %#x fora do arquivo", unsigned(at));
    put32(&data[at], FONT_ADDRESS + FONT_PREFIX + offset);
}

void relocate_sections(std::vector<uint8_t> &data) {
    if (data.size() < 20 || memcmp(&data[0], "CFNT", 4) || data[4] != 0xFF || data[5] != 0xFE || le32(&data[12]) != data.size())
        fatal("fonte compartilhada: cabecalho invalido");
    size_t offset = size_t(data[6]) | (size_t(data[7]) << 8);
    uint32_t sections = le32(&data[16]);
    bool info = false, sheets = false;
    for (uint32_t i = 0; i < sections; ++i) {
        if (data.size() - offset < 8) fatal("fonte compartilhada: secao truncada");
        const char *tag = (const char *)&data[offset];
        uint32_t size = le32(&data[offset + 4]);
        if (size < 8 || size > data.size() - offset) fatal("fonte compartilhada: tamanho de secao invalido");
        if (!memcmp(tag, "FINF", 4) && size >= 32) {
            relocate(data, offset + 16);
            relocate(data, offset + 20);
            relocate(data, offset + 24);
            info = true;
        } else if (!memcmp(tag, "TGLP", 4) && size >= 32) {
            relocate(data, offset + 28);
            sheets = true;
        } else if (!memcmp(tag, "CWDH", 4) && size >= 16) {
            relocate(data, offset + 12);
        } else if (!memcmp(tag, "CMAP", 4) && size >= 20) {
            relocate(data, offset + 16);
        }
        offset += size;
    }
    if (!info || !sheets) fatal("fonte compartilhada: secoes invalidas");
    data[3] = 'U';
}

std::shared_ptr<kernel::SharedMemory> load_font() {
    std::vector<uint8_t> data;
    std::string path = os::join(os::data_dir(), "data\\shared-font.bcfnt");
    const char *source = "data\\shared-font.bcfnt";
    if (!os::read_file(path, data)) {
        // sem a fonte gerada do PC: a fonte de mensagens do proprio jogo faz o papel da do sistema
        source = "RomFS /Font/MessageFont20.bcfnt";
        if (!dump().romfs_file("/Font/MessageFont20.bcfnt", data)) fatal("fonte compartilhada indisponivel");
    }
    relocate_sections(data);
    std::shared_ptr<kernel::SharedMemory> font = std::make_shared<kernel::SharedMemory>();
    font->name = "APT shared font";
    font->address = FONT_ADDRESS;
    font->size = uint32_t(mem::page_up(FONT_PREFIX + data.size()));
    font->mapped = true;
    mem::commit(FONT_ADDRESS, font->size);
    kernel::Region rg;
    rg.size = font->size, rg.perm = 1, rg.state = 6;
    kernel::k().regions[FONT_ADDRESS] = rg;
    mem::write32(FONT_ADDRESS, 2);  // carga concluida
    mem::write32(FONT_ADDRESS + 4, 1);
    mem::write32(FONT_ADDRESS + 8, uint32_t(data.size()));
    memcpy(mem::ptr(FONT_ADDRESS + FONT_PREFIX), &data[0], data.size());
    LOG("APT: fonte compartilhada de %s (%u bytes)", source, unsigned(data.size()));
    return font;
}

// ---- APT ----
const uint32_t APPID_HOMEMENU = 0x101;
const uint32_t APPID_APPLICATION = 0x300;
const uint32_t APPID_ERROR = 0x406;
const uint32_t SIGNAL_WAKEUP = 1;
const uint32_t SIGNAL_RESPONSE = 3;
const uint32_t SIGNAL_WAKEUP_BY_EXIT = 10;
const uint32_t ERROR_PARAM_SIZE = 0xF80;
const uint32_t ERROR_RESULT_OFFSET = 0xF70;

// ---- seletor de Mii (applet 0x402) ----
// O Coin Rush abre o seletor para escolher o Mii do jogador. Aqui ele responde na hora, como o HLE do Citra: um Mii
// comum (nao convidado) montado pelo formato publico do 3dbrew ("Mii#Mii format", "Mii Selector"), com rosto nos
// valores padrao do Mii Maker. Resultado de 0x84 bytes: codigo, convidado?, indice do convidado (big-endian),
// dados do Mii (0x5C), 2 bytes, CRC-16 CCITT dos 0x5E bytes anteriores (big-endian), nome do convidado.
const uint32_t APPID_MII_SELECTOR = 0x402;
const uint32_t MII_CONFIG_SIZE = 0x104;
const uint32_t MII_RESULT_SIZE = 0x84;

uint16_t crc16_ccitt(const uint8_t *p, size_t n) {
    uint32_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= uint32_t(p[i]) << 8;
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) : (crc << 1);
    }
    return uint16_t(crc);
}

std::vector<uint8_t> mii_selector_result() {
    std::vector<uint8_t> r(MII_RESULT_SIZE, 0);
    uint8_t *m = &r[0x0C];  // dados do Mii
    m[0x00] = 3;     // versao
    m[0x01] = 0x01;  // pode copiar
    m[0x03] = 0x30;  // criado num 3DS
    static const uint8_t system_id[8] = {0x4E, 0x53, 0x4D, 0x42, 0x32, 0x58, 0x33, 0x36};
    memcpy(m + 0x04, system_id, 8);
    static const uint8_t mii_id[4] = {0x80, 0x00, 0x00, 0x01};  // bit 31: Mii comum
    memcpy(m + 0x0C, mii_id, 4);
    static const uint8_t mac[6] = {0x02, 0x4E, 0x53, 0x4D, 0x42, 0x32};
    memcpy(m + 0x10, mac, 6);
    const char *name = "Jogador";
    for (int i = 0; name[i] && i < 10; i++) m[0x1A + 2 * i] = uint8_t(name[i]);
    m[0x2E] = 64, m[0x2F] = 64;  // altura e largura
    m[0x32] = 33;                // cabelo
    m[0x33] = 1;                 // cor do cabelo
    put32(m + 0x34, 2 | (4u << 9) | (3u << 13) | (4u << 16) | (2u << 21) | (12u << 25));             // olhos
    put32(m + 0x38, 6 | (1u << 5) | (4u << 8) | (3u << 12) | (6u << 16) | (2u << 21) | (10u << 25));  // sobrancelhas
    put16(m + 0x3C, 1 | (4u << 5) | (9u << 9));    // nariz
    put16(m + 0x3E, 23 | (4u << 9) | (3u << 13));  // boca
    put16(m + 0x40, 13);                           // altura da boca
    put16(m + 0x42, (4u << 6) | (10u << 10));      // bigode (escala e altura)
    put16(m + 0x44, (4u << 7) | (10u << 11));      // oculos (escala e altura)
    put16(m + 0x46, (4u << 1) | (2u << 5) | (20u << 10));  // pinta (desligada)
    r[0x08] = r[0x09] = r[0x0A] = r[0x0B] = 0xFF;  // nenhum convidado
    uint16_t crc = crc16_ccitt(&r[0x0C], 0x5E);
    r[0x6A] = uint8_t(crc >> 8), r[0x6B] = uint8_t(crc);
    return r;
}

struct Parameter {
    uint32_t sender, signal;
    kernel::Handle handle;
    Parameter() : sender(0), signal(0), handle(0) {}
    Parameter(uint32_t s, uint32_t g, kernel::Handle h) : sender(s), signal(g), handle(h) {}
};

struct Apt : Service {
    std::shared_ptr<kernel::Mutex> lock;
    std::shared_ptr<kernel::Event> notification, parameter_event;
    bool has_parameter;
    Parameter parameter;
    uint32_t cpu_time_limit;
    uint32_t prepared_applet;  // applet de biblioteca preparado (erro ou seletor de Mii); 0 = nenhum
    std::vector<uint8_t> applet_reply;
    std::shared_ptr<kernel::SharedMemory> font;

    Apt()
        : Service("APT"), lock(std::make_shared<kernel::Mutex>()),
          notification(std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, std::string("APT notification"))),
          parameter_event(std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, std::string("APT parameter"))),
          has_parameter(false), cpu_time_limit(0), prepared_applet(0) {}

    void send_parameter(const Parameter &p) {
        parameter = p;
        has_parameter = true;
        parameter_event->signal();
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001: {  // GetLockHandle
            Request::Response r = req.reply(3, 2);
            r.push(req.arg(0));
            r.push(0);
            r.push_handle(kernel::add_handle(lock));
            break;
        }
        case 0x0002: {  // Initialize
            Request::Response r = req.reply(1, 3);
            r.push_handle2(kernel::add_handle(notification), kernel::add_handle(parameter_event));
            LOG_IPC("APT Initialize app id %#x", req.arg(0));
            break;
        }
        case 0x0003:  // Enable: o sistema responde acordando a aplicacao
            req.reply(1, 0);
            send_parameter(Parameter(APPID_HOMEMENU, SIGNAL_WAKEUP, 0));
            break;
        case 0x0009: {  // IsRegistered
            uint32_t app = req.arg(0);
            bool registered = app == APPID_HOMEMENU || app == APPID_APPLICATION || app == 0 ||
                              (prepared_applet && app == prepared_applet);
            Request::Response r = req.reply(2, 0);
            r.push(registered ? 1 : 0);
            break;
        }
        case 0x000B: {  // InquireNotification
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x000C: {  // SendParameter: o applet de biblioteca pede memoria de captura
            if (!prepared_applet || req.arg(1) != prepared_applet || req.arg(2) != 2 || req.arg(3) != 0x20)
                unimplemented(*this, req);
            uint32_t size = mem::read32(req.arg(7));
            if (!size || size > 0x00400000) {
                req.reply(1, 0, kernel::RESULT_INVALID_COMBINATION);
                break;
            }
            std::shared_ptr<kernel::SharedMemory> capture = std::make_shared<kernel::SharedMemory>();
            capture->name = "APT error capture";
            capture->size = size;
            req.reply(1, 0);
            send_parameter(Parameter(prepared_applet, SIGNAL_RESPONSE, kernel::add_handle(capture)));
            break;
        }
        case 0x000D:    // ReceiveParameter
        case 0x000E: {  // GlanceParameter
            if (!has_parameter) {
                req.reply(1, 0, 0xC8A0CFEF);
                break;
            }
            uint32_t size = parameter.signal == SIGNAL_WAKEUP_BY_EXIT ? std::min<uint32_t>(req.arg(1), uint32_t(applet_reply.size())) : 0;
            Request::Response r = req.reply(4, 4);
            r.push(parameter.sender);
            r.push(parameter.signal);
            r.push(size);
            kernel::Handle h = parameter.handle;
            if (h && req.id() == 0x000E) h = kernel::add_handle(kernel::get_handle(h));
            r.push_handle(h, true);
            req.push_static_buffer(r, 0, size ? &applet_reply[0] : nullptr, size);
            if (req.id() == 0x000D) has_parameter = false;
            break;
        }
        case 0x0018:  // PrepareToStartLibraryApplet (applet de erro ou seletor de Mii)
            if (req.arg(0) != APPID_ERROR && req.arg(0) != APPID_MII_SELECTOR) unimplemented(*this, req);
            prepared_applet = req.arg(0);
            req.reply(1, 0);
            break;
        case 0x001E: {  // StartLibraryApplet: o applet responde na hora
            const uint8_t *input = mem::ptr(req.arg(5));
            if (prepared_applet == APPID_ERROR && req.arg(0) == APPID_ERROR && req.arg(1) == ERROR_PARAM_SIZE) {
                // aviso de erro dispensado sem concordancia; o jogo segue offline
                applet_reply.assign(input, input + req.arg(1));
                memset(&applet_reply[ERROR_RESULT_OFFSET], 0, 6);
                LOG("APT: aviso de erro dispensado (tipo %u, codigo %u)", input[0], le32(input + 4));
            } else if (prepared_applet == APPID_MII_SELECTOR && req.arg(0) == APPID_MII_SELECTOR &&
                       req.arg(1) >= MII_CONFIG_SIZE) {
                applet_reply = mii_selector_result();
                LOG("APT: seletor de Mii respondido com um Mii padrao (cancelar %u, convidados %u)", input[0], input[1]);
            } else {
                unimplemented(*this, req);
            }
            uint32_t from = prepared_applet;
            prepared_applet = 0;
            req.reply(1, 0);
            send_parameter(Parameter(from, SIGNAL_WAKEUP_BY_EXIT, 0));
            break;
        }
        case 0x003B:
        case 0x0043:
        case 0x0055:
            req.reply(1, 0);
            break;
        case 0x003E:
            LOG("apt: comando %#06x: sem manual eletronico aqui", req.id());
            req.reply(1, 0);
            break;
        case 0x0040:  // SendCaptureBufferInfo
            if (!prepared_applet || req.arg(0) != 0x20) unimplemented(*this, req);
            req.reply(1, 0);
            break;
        case 0x0044: {  // GetSharedFont
            if (!font) font = load_font();
            Request::Response r = req.reply(2, 2);
            r.push(font->address);
            r.push_handle(kernel::add_handle(font));
            break;
        }
        case 0x004B: {  // AppletUtility
            uint32_t out_size = std::min<uint32_t>(req.arg(2), 0x100);
            uint8_t zeros[0x100] = {0};
            Request::Response r = req.reply(2, 2);
            r.push(kernel::RESULT_OK);
            req.push_static_buffer(r, 0, zeros, out_size);
            break;
        }
        case 0x004F:
            cpu_time_limit = req.arg(1);
            req.reply(1, 0);
            break;
        case 0x0050: {
            Request::Response r = req.reply(2, 0);
            r.push(cpu_time_limit);
            break;
        }
        case 0x0101:
        case 0x0102:
        case 0x0103: {
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

}  // namespace

std::shared_ptr<Service> make_srv() { return std::make_shared<Srv>(); }
std::shared_ptr<Service> make_errf() { return std::make_shared<ErrF>(); }

void register_apt() {
    std::shared_ptr<Service> apt = std::make_shared<Apt>();
    register_service("APT:A", apt);
    register_service("APT:U", apt);
    register_service("APT:S", apt);
}

}  // namespace hle
