// Servicos de sistema: cfg (configuracao), ptm (energia), hid (controles), frd (amigos), cecd (StreetPass), os que
// so precisam responder sucesso (am:app, ssl:C, ndm:u, nim:aoc, boss) e os que nao existem aqui (ac, soc, http,
// cam, nfc, ir, qtm, lcd, boss:M), respondidos como "indisponivel" para o menu seguir em vez de o jogo parar.
//
// Portados de runtime/src/hle/{cfg,ptm,hid,frd,cecd,stubs,offline}.cpp do Clockwork (MIT, (c) 2026 watchmakerers),
// com os idiomas extras do NSMB2 Recompiled (MIT, Okxmir) no cfg (service.cpp). Big-endian: os blocos de
// configuracao e a memoria do HID sao montados byte a byte em little-endian.
#include "service.h"
#include "../core/dump.h"
#include "../core/log.h"
#include "../core/os.h"
#include "../frontend/frontend.h"

namespace hle {
namespace {

std::string args_of(const Request &req) {
    std::string args;
    for (uint32_t i = 0; i < std::min<uint32_t>(req.normal_count(), 6); i++) {
        char buf[16];
        _snprintf(buf, sizeof(buf), " %08x", req.arg(int(i)));
        args += buf;
    }
    return args;
}

// identificador do console: aleatorio, guardado na pasta de dados (os jogos distinguem consoles por ele)
uint64_t console_id() {
    static uint64_t id = 0;
    if (id) return id;
    std::string path = os::join(os::data_dir(), "console_id.bin");
    std::vector<uint8_t> raw;
    if (os::read_file(path, raw) && raw.size() == 8) {
        id = le64(&raw[0]);
    } else {
        uint64_t x = os::now_ns() ^ (uint64_t(os::now_ns() / 1000000ull) << 32) ^ 0x9E3779B97F4A7C15ull;
        x ^= x >> 33, x *= 0xFF51AFD7ED558CCDull, x ^= x >> 33, x *= 0xC4CEB9FE1A85EC53ull, x ^= x >> 33;
        id = x | 1;
        uint8_t out[8];
        put64(out, id);
        os::write_file(path, out, 8);
    }
    return id;
}

// ---- cfg ----

std::vector<uint8_t> bytes(const uint8_t *p, size_t n) { return std::vector<uint8_t>(p, p + n); }
std::vector<uint8_t> utf16(const char *s, size_t size) {
    std::vector<uint8_t> out(size, 0);
    for (size_t i = 0; s[i] && i * 2 + 1 < size; i++) out[i * 2] = uint8_t(s[i]);
    return out;
}

struct Cfg : Service {
    std::map<uint32_t, std::vector<uint8_t> > blocks;
    std::set<uint32_t> logged;

    Cfg() : Service("cfg") {
        const ConsoleIdentity &id = console_identity();
        static const float stereo[8] = {62.0f, 289.0f, 76.8f, 46.08f, 10.0f, 5.0f, 55.58f, 21.57f};  // camera estereo
        std::vector<uint8_t> &cam = blocks[0x00050005];
        cam.resize(32);
        for (int i = 0; i < 8; i++) put32(&cam[i * 4], float_bits(stereo[i]));
        const uint8_t sound[1] = {1};  // saida de som: estereo
        blocks[0x00070001] = bytes(sound, 1);
        blocks[0x000A0000] = utf16("Player", 0x1C);  // nome do usuario
        const uint8_t birthday[2] = {3, 25};          // mes, dia
        blocks[0x000A0001] = bytes(birthday, 2);
        blocks[0x000A0002] = bytes(&id.language, 1);
        const uint8_t country[4] = {0, 0, 0, id.country};
        blocks[0x000B0000] = bytes(country, 4);
        blocks[0x000C0000] = std::vector<uint8_t>(0xC0, 0);  // controle dos pais: nenhum
        const uint8_t eula[4] = {0x7F, 0, 0x7F, 0};          // versao do EULA aceita
        blocks[0x000D0000] = bytes(eula, 4);
        blocks[0x000F0004] = std::vector<uint8_t>(4, 0);  // modelo: 3DS
        uint64_t cid = console_id();
        uint8_t raw[8];
        put64(raw, cid);
        blocks[0x00090000] = bytes(raw, 8);
        blocks[0x00090001] = bytes(raw, 8);
        put32(raw, uint32_t(cid >> 48));
        blocks[0x00090002] = bytes(raw, 4);
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001: {  // GetConfigInfoBlk2(tamanho, bloco) -> dados num buffer mapeado
            uint32_t size = req.arg(0), id = req.arg(1), desc = req.arg(2), dest = req.arg(3);
            std::map<uint32_t, std::vector<uint8_t> >::const_iterator it = blocks.find(id);
            memset(mem::ptr(dest), 0, size);
            if (it != blocks.end()) {
                memcpy(mem::ptr(dest), &it->second[0], std::min<size_t>(size, it->second.size()));
            } else if (logged.insert(id).second) {
                LOG("cfg: bloco %08x (%u bytes) sem padrao; devolvendo zeros", id, size);
            }
            Request::Response r = req.reply(1, 2);
            r.push(desc);
            r.push(dest);
            break;
        }
        case 0x0002: {  // SecureInfoGetRegion
            Request::Response r = req.reply(2, 0);
            r.push(console_identity().region);
            break;
        }
        case 0x0003: {  // GenHashConsoleUnique(sal) -> um hash estavel por console
            uint64_t h = console_id() ^ (uint64_t(req.arg(0)) << 20);
            h = (h ^ (h >> 31)) * 0x7FB5D329728EA185ull, h ^= h >> 27;
            Request::Response r = req.reply(3, 0);
            r.push(uint32_t(h));
            r.push(uint32_t(h >> 32) & 0xFFFFF);
            break;
        }
        case 0x0004: {  // GetRegionCanadaUSA
            Request::Response r = req.reply(2, 0);
            r.push(console_identity().region == 1 ? 1 : 0);
            break;
        }
        case 0x0005: {  // GetSystemModel: 0 = 3DS
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x0006: {  // GetModelNintendo2DS: 1 = nao e 2DS
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- ptm: console carregando, tampa aberta, bateria cheia, nenhum passo ----

struct Ptm : Service {
    Ptm() : Service("ptm") {}
    void reply_u32(Request &req, uint32_t v) {
        Request::Response r = req.reply(2, 0);
        r.push(v);
    }
    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001:  // RegisterAlarmClient
        case 0x0002:  // SetRtcAlarm
        case 0x0004:  // CancelRtcAlarm
        case 0x000D:  // SetPedometerRecordingMode
            req.reply(1, 0);
            break;
        case 0x0003: {  // GetRtcAlarm
            Request::Response r = req.reply(3, 0);
            r.push64(0);
            break;
        }
        case 0x0005: reply_u32(req, 1); break;  // GetAdapterState: carregador ligado
        case 0x0006: reply_u32(req, 1); break;  // GetShellState: tampa aberta
        case 0x0007: reply_u32(req, 5); break;  // GetBatteryLevel: cheia
        case 0x0008: reply_u32(req, 1); break;  // GetBatteryChargeState: carregando
        case 0x0009: reply_u32(req, 0); break;  // GetPedometerState
        case 0x000C: reply_u32(req, 0); break;  // GetTotalStepCount
        case 0x000E: reply_u32(req, 0); break;  // GetPedometerRecordingMode
        case 0x000B: {  // GetStepHistory(horas, inicio) -> u16 por hora num buffer mapeado
            uint32_t hours = req.arg(0), desc = req.arg(3), dest = req.arg(4);
            memset(mem::ptr(dest), 0, hours * 2);
            Request::Response r = req.reply(1, 2);
            r.push(desc);
            r.push(dest);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- hid: botoes, direcional analogico, tela de toque e sensores pela memoria compartilhada ----
// O modulo HID do 3DS atualiza aneis de amostras recentes e sinaliza um evento; o jogo le a ultima. Um timer do
// kernel faz o mesmo aqui com a entrada do frontend.

const uint32_t HID_SHARED_SIZE = 0x2B0;
const uint64_t HID_UPDATE_NS = 1000000000ull / 60;
const uint32_t PAD = 0x000, TOUCH = 0x0A8, ACCEL = 0x108, GYRO = 0x158;

frontend::Input current_input() {
    frontend::Input in = frontend::input();
    const int THRESHOLD = 40;  // bits de direcao do analogico que o modulo HID deriva
    if (in.circle_x > THRESHOLD) in.buttons |= 1u << 28;
    if (in.circle_x < -THRESHOLD) in.buttons |= 1u << 29;
    if (in.circle_y > THRESHOLD) in.buttons |= 1u << 30;
    if (in.circle_y < -THRESHOLD) in.buttons |= 1u << 31;
    return in;
}

struct Hid;
// Functor de actualizacion HID (antes lambda; SNC/C++03 no tiene lambdas). Definido tras Hid.
struct HidTick {
    Hid *self;
    HidTick() : self(0) {}
    explicit HidTick(Hid *s) : self(s) {}
    void operator()() const;
};
struct Hid : Service {
    std::shared_ptr<kernel::SharedMemory> shared;
    std::shared_ptr<kernel::Event> pad0, pad1, accel, gyro, debug;
    uint32_t pad_index, touch_index, accel_index, gyro_index;
    uint32_t previous_buttons;
    bool started;

    Hid() : Service("hid"), pad_index(7), touch_index(7), accel_index(7), gyro_index(7), previous_buttons(0),
            started(false) {
        shared = std::make_shared<kernel::SharedMemory>();
        shared->size = HID_SHARED_SIZE;
        shared->name = "HID";
        pad0 = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "HID pad 0");
        pad1 = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "HID pad 1");
        accel = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "HID accel");
        gyro = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "HID gyro");
        debug = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "HID debug pad");
    }

    void w32(uint32_t off, uint32_t v) { mem::write32(shared->address + off, v); }
    void w64(uint32_t off, uint64_t v) { mem::write64(shared->address + off, v); }
    uint64_t r64(uint32_t off) { return mem::read64(shared->address + off); }

    // uma atualizacao de todos os aneis, como a amostragem do modulo HID (com a trava do kernel)
    void update() {
        if (!shared->mapped) return;
        uint64_t now = kernel::ticks();
        frontend::Input in = current_input();
        uint32_t circle = uint32_t(uint16_t(in.circle_x)) | (uint32_t(uint16_t(in.circle_y)) << 16);

        // pad: cabecalho (ticks, indice, estado cru, analogico) e 8 entradas de 0x10 bytes em 0x28
        pad_index = (pad_index + 1) % 8;
        uint32_t pressed = in.buttons & ~previous_buttons, released = previous_buttons & ~in.buttons;
        previous_buttons = in.buttons;
        w64(PAD + 0x08, r64(PAD));
        w64(PAD + 0x00, now);
        w32(PAD + 0x10, pad_index);
        w32(PAD + 0x1C, in.buttons);
        w32(PAD + 0x20, circle);
        uint32_t e = PAD + 0x28 + pad_index * 0x10;
        w32(e + 0, in.buttons);
        w32(e + 4, pressed);
        w32(e + 8, released);
        w32(e + 12, circle);

        // toque: cabecalho e 8 entradas de 8 bytes em 0x20
        touch_index = (touch_index + 1) % 8;
        w64(TOUCH + 0x08, r64(TOUCH));
        w64(TOUCH + 0x00, now);
        w32(TOUCH + 0x10, touch_index);
        uint32_t t = TOUCH + 0x20 + touch_index * 8;
        w32(t, uint32_t(in.touch_x) | (uint32_t(in.touch_y) << 16));
        w32(t + 4, in.touching ? 1 : 0);

        // acelerometro e giroscopio: aparelho parado
        accel_index = (accel_index + 1) % 8;
        w64(ACCEL, now);
        w32(ACCEL + 0x10, accel_index);
        gyro_index = (gyro_index + 1) % 32;
        w64(GYRO, now);
        w32(GYRO + 0x10, gyro_index);

        pad0->signal();
        pad1->signal();
        accel->signal();
        gyro->signal();
    }

    void start_updates() {
        if (started) return;
        started = true;
        kernel::schedule_periodic(HID_UPDATE_NS, std::function<void()>(HidTick(this)));
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x000A: {  // GetIPCHandles -> memoria, eventos pad 0/1, acelerometro, giroscopio, pad de depuracao
            Request::Response r = req.reply(1, 7);
            kernel::Handle hs[6] = {kernel::add_handle(shared), kernel::add_handle(pad0), kernel::add_handle(pad1),
                                    kernel::add_handle(accel),  kernel::add_handle(gyro), kernel::add_handle(debug)};
            r.push_handles(hs, 6, false);
            start_updates();
            break;
        }
        case 0x0011:  // EnableAccelerometer
        case 0x0012:  // DisableAccelerometer
        case 0x0013:  // EnableGyroscopeLow
        case 0x0014:  // DisableGyroscopeLow
            req.reply(1, 0);
            break;
        case 0x0015: {  // GetGyroscopeLowRawToDpsCoefficient
            Request::Response r = req.reply(2, 0);
            r.push(float_bits(14.375f));
            break;
        }
        case 0x0016: {  // GetGyroscopeLowCalibrateParam -> 0x14 bytes
            Request::Response r = req.reply(6, 0);
            for (int i = 0; i < 5; i++) r.push(0);
            break;
        }
        case 0x0017: {  // GetSoundVolume
            Request::Response r = req.reply(2, 0);
            r.push(0x3F);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- frd: perfil do console, offline, sem amigos; comandos desconhecidos sao registrados e dao sucesso ----

struct Frd : Service {
    Frd() : Service("frd:u") {}
    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0032:  // SetClientSdkVersion
            req.reply(1, 0);
            break;
        case 0x0001:    // HasLoggedIn -> nao
        case 0x0002: {  // IsOnline -> nao
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x0005: {  // GetMyFriendKey -> id principal, preenchimento, codigo de amigo
            Request::Response r = req.reply(5, 0);
            r.push(uint32_t((console_id() * 0x9E3779B97F4A7C15ull) >> 32) | 1);
            r.push(0);
            r.push64(0);
            break;
        }
        case 0x0006: {  // GetMyProfile -> regiao, pais, area, idioma, plataforma (8 bytes)
            Request::Response r = req.reply(3, 0);
            const ConsoleIdentity &id = console_identity();
            r.push(uint32_t(id.region) | (uint32_t(id.country) << 8) | (uint32_t(id.language) << 24));
            r.push(0x00000001);
            break;
        }
        case 0x0009: {  // GetMyScreenName -> 11 unidades UTF-16
            Request::Response r = req.reply(7, 0);
            const char *name = "Player";
            uint16_t units[12];
            memset(units, 0, sizeof(units));
            for (size_t i = 0; name[i] && i < 10; i++) units[i] = uint16_t(name[i]);
            for (int i = 0; i < 6; i++) r.push(uint32_t(units[i * 2]) | (uint32_t(units[i * 2 + 1]) << 16));
            break;
        }
        case 0x0011: {  // GetFriendKeyList(deslocamento, maximo) -> quantidade, buffer estatico: nenhum
            Request::Response r = req.reply(2, 2);
            r.push(0);
            req.push_static_buffer(r, 0, nullptr, 0);
            break;
        }
        default:
            LOG("frd: comando %#06x%s", req.id(), args_of(req).c_str());
            req.reply(1, 0);
        }
    }
};

void HidTick::operator()() const { self->update(); }

// ---- cecd: StreetPass parado, nada trocado; caixas em arquivos da pasta de dados ----

// arquivo de caixa inexistente: "sem dados" (1007), resumo "nao encontrado", modulo CEC (66), nivel status. O NSMB2
// (0x3964f4) so aceita 0xC8810BEA, 0xC8810BEF, 0xC8A10BF0 e 0xC8610BF3 e chama svcBreak com qualquer outro; o codigo
// antigo (0xC880BBFA, modulo 46) derrubava o jogo quando o jogador recusava o StreetPass no Coin Rush
const uint32_t CECD_NOT_FOUND = 0xC8810BEF;

std::string box_file(uint32_t title, uint32_t type) {
    std::string dir = os::join(os::data_dir(), "cec");
    os::make_dirs(dir);
    char name[32];
    _snprintf(name, sizeof(name), "%08x_%u.bin", title, type);
    return os::join(dir, name);
}

struct Cecd : Service {
    std::shared_ptr<kernel::Event> info, change;
    Cecd() : Service("cecd") {
        info = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "CECD info");
        change = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "CECD state change");
    }
    void handle(Request &req) override {
        switch (req.id()) {
        case 0x000C:  // Start
        case 0x000D:  // Stop
            req.reply(1, 0);
            break;
        case 0x000E: {  // GetCecStateAbbreviated: 1 = parado
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        case 0x000F: {  // GetCecInfoEventHandle
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(info));
            break;
        }
        case 0x0010: {  // GetChangeStateEventHandle
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(change));
            break;
        }
        case 0x0011: {  // OpenAndWrite(tamanho, titulo, tipo, flags, pid, buffer)
            uint32_t size = req.arg(0), desc = req.arg(6), src = req.arg(7);
            os::write_file(box_file(req.arg(1), req.arg(2)), mem::ptr(src), size);
            Request::Response r = req.reply(1, 2);
            r.push(desc);
            r.push(src);
            break;
        }
        case 0x0012: {  // OpenAndRead(tamanho, titulo, tipo, flags, pid, buffer) -> lidos
            uint32_t size = req.arg(0), desc = req.arg(6), dest = req.arg(7);
            std::vector<uint8_t> data;
            if (!os::read_file(box_file(req.arg(1), req.arg(2)), data)) {
                LOG("cecd: OpenAndRead titulo %08x tipo %u flags %#x tamanho %#x: nao existe", req.arg(1), req.arg(2),
                    req.arg(3), size);
                req.reply(1, 0, CECD_NOT_FOUND);
                break;
            }
            uint32_t n = std::min<uint32_t>(size, uint32_t(data.size()));
            if (n) memcpy(mem::ptr(dest), &data[0], n);
            Request::Response r = req.reply(2, 2);
            r.push(n);
            r.push(desc);
            r.push(dest);
            break;
        }
        case 0x0009:  // Delete(titulo, tipo, ...)
            os::remove_file(box_file(req.arg(0), req.arg(1)));
            req.reply(1, 0);
            break;
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- servicos em que basta o sucesso: cada comando listado devolve sucesso e N palavras zero ----

struct Stub : Service {
    std::map<uint16_t, uint32_t> outputs;
    Stub(const std::string &n, const uint16_t (*list)[2], size_t count) : Service(n) {
        for (size_t i = 0; i < count; i++) outputs[list[i][0]] = list[i][1];
    }
    void handle(Request &req) override {
        std::map<uint16_t, uint32_t>::const_iterator it = outputs.find(req.id());
        if (it == outputs.end()) unimplemented(*this, req);
        Request::Response r = req.reply(1 + it->second, 0);
        for (uint32_t i = 0; i < it->second; i++) r.push(0);
    }
};

// ssl:C: sem rede aqui, so Initialize e o gerador de numeros aleatorios funcionam; o resto falha como offline
struct SslC : Service {
    uint64_t rng;
    bool warned;
    SslC() : Service("ssl:C"), rng(os::now_ns() | 1), warned(false) {}
    uint8_t next() {
        rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
        return uint8_t(rng >> 24);
    }
    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001:
            req.reply(1, 0);
            break;
        case 0x0011: {  // GenerateRandomData(tamanho, buffer mapeado)
            uint32_t size = req.arg(0), addr = req.arg(2);
            for (uint32_t i = 0; i < size; i++) mem::ptr(addr)[i] = next();
            Request::Response r = req.reply(1, 2);
            r.push(req.arg(1));
            r.push(addr);
            break;
        }
        default:
            if (!warned) LOG("ssl:C: comando %#x recusado (sem rede)", req.id());
            warned = true;
            req.reply(1, 0, 0xD8A0B801);  // um estado que o jogo trata como "conexao falhou"
        }
    }
};

// am:app: titulos instalados e DLC. A DLC do usuario (data\dlc, em claro) aparece como instalada no cartao SD, com
// todos os conteudos baixados e comprados; sem ela, contagens zero e listas vazias. Leiautes pelo 3dbrew (AM):
// ContentInfo {u16 indice, u16 tipo, u32 id, u64 tamanho, u8 estado (1 baixado, 2 comprado), 7 de enchimento},
// TitleInfo {u64 titulo, u64 tamanho, u16 versao, u16, u32 tipo}, TicketInfo {u64 titulo, u64 ticket, u16 versao,
// u16, u32 tamanho}, todos de 0x18 bytes.
struct AmApp : Service {
    uint32_t logged;
    AmApp() : Service("am:app"), logged(0) {}

    static uint64_t tid(const Request &req, int i) { return uint64_t(req.arg(i)) | (uint64_t(req.arg(i + 1)) << 32); }
    static bool is_dlc(uint64_t t) { return dlc().ok && t == dlc().title_id; }
    static void content_info(uint8_t *e, const DlcContent &c) {
        memset(e, 0, 0x18);
        put16(e, c.index);
        put16(e + 2, c.type);
        put32(e + 4, c.id);
        put64(e + 8, c.size);
        e[0x10] = 3;
    }
    // par (descritor, endereco) de buffer mapeado k depois das palavras normais; capacidade em entradas de 0x18
    static uint32_t buffer(const Request &req, uint32_t k, uint32_t *desc, uint32_t *cap) {
        uint32_t at = 1 + req.normal_count() + 2 * k;
        *desc = req.in[at];
        *cap = (req.in[at] >> 4) / 0x18;
        return req.in[at + 1];
    }

    void handle(Request &req) override {
        uint32_t normals = req.normal_count(), translates = req.in[0] & 0x3F;
        if (logged < 48) {  // o que o jogo pergunta, para conferir no log do console
            logged++;
            LOG("am:app: comando %#06x args %08x %08x %08x %08x %08x", req.id(), req.arg(0), req.arg(1), req.arg(2),
                req.arg(3), req.arg(4));
        }
        DlcPackage &d = dlc();
        switch (req.id()) {
        case 0x1001: {  // GetDLCContentInfoCount(midia, titulo)
            Request::Response r = req.reply(2, 0);
            r.push(is_dlc(tid(req, 1)) ? uint32_t(d.contents.size()) : 0);
            break;
        }
        case 0x1002: {  // FindDLCContentInfos(midia, titulo, quantidade, [indices u16], [saida])
            uint32_t din, dout, cap_in, cap;
            uint32_t in = buffer(req, 0, &din, &cap_in), out = buffer(req, 1, &dout, &cap);
            uint32_t count = std::min(req.arg(3), cap);
            bool all = is_dlc(tid(req, 1));
            for (uint32_t i = 0; i < count; i++) {
                const DlcContent *c = all ? d.content(le16(mem::ptr(in + 2 * i))) : nullptr;
                if (c) content_info(mem::ptr(out + 0x18 * i), *c);
                else all = false, memset(mem::ptr(out + 0x18 * i), 0, 0x18);
            }
            Request::Response r = req.reply(1, 4, all ? kernel::RESULT_OK : 0xD8A083FAu);
            r.push(din), r.push(in), r.push(dout), r.push(out);
            break;
        }
        case 0x1003: {  // ListDLCContentInfos(quantidade, midia, titulo, inicio, [saida]) -> lidos
            uint32_t desc, cap, out = buffer(req, 0, &desc, &cap), n = 0;
            if (is_dlc(tid(req, 2)))
                for (uint32_t i = req.arg(4); i < d.contents.size() && n < std::min(req.arg(0), cap); i++, n++)
                    content_info(mem::ptr(out + 0x18 * n), d.contents[i]);
            Request::Response r = req.reply(2, 2);
            r.push(n), r.push(desc), r.push(out);
            break;
        }
        case 0x1005: {  // GetDLCTitleInfos(midia, quantidade, [titulos u64], [saida])
            uint32_t din, dout, cap_in, cap;
            uint32_t in = buffer(req, 0, &din, &cap_in), out = buffer(req, 1, &dout, &cap);
            uint32_t count = std::min(req.arg(1), cap);
            bool all = true;
            for (uint32_t i = 0; i < count; i++) {
                uint8_t *e = mem::ptr(out + 0x18 * i);
                uint64_t t = le64(mem::ptr(in + 8 * i));
                memset(e, 0, 0x18);
                if (!is_dlc(t)) {
                    all = false;
                    continue;
                }
                put64(e, t);
                put64(e + 8, d.total_size);
                put16(e + 0x10, d.version);
                put32(e + 0x14, d.title_type);
            }
            Request::Response r = req.reply(1, 4, all ? kernel::RESULT_OK : 0xD8A083FAu);
            r.push(din), r.push(in), r.push(dout), r.push(out);
            break;
        }
        case 0x1006: {  // GetNumDataTitleTickets(titulo)
            Request::Response r = req.reply(2, 0);
            r.push(is_dlc(tid(req, 0)) ? 1 : 0);
            break;
        }
        case 0x1007:    // ListDLCTicketInfos(quantidade, titulo, inicio, [saida]) -> lidos
        case 0x1008: {  // ListDataTitleTicketInfos(quantidade, titulo, inicio, [saida]) -> lidos
            uint32_t desc, cap, out = buffer(req, 0, &desc, &cap), n = 0;
            if (is_dlc(tid(req, 1)) && req.arg(3) == 0 && req.arg(0) && cap) {
                uint8_t *e = mem::ptr(out);
                memset(e, 0, 0x18);
                put64(e, d.title_id);
                put64(e + 8, d.ticket_id);
                put16(e + 0x10, d.version);
                n = 1;
            }
            Request::Response r = req.reply(2, 2);
            r.push(n), r.push(desc), r.push(out);
            break;
        }
        case 0x100C:  // GetNumExistingContentInfos
        case 0x100D:  // ListExistingContentInfos
        case 0x100E:  // GetPatchTitleInfos
        {
            Request::Response r = req.reply(2, translates);
            r.push(0);
            for (uint32_t i = 0; i < translates; i++) r.push(req.arg(int(normals + i)));
            break;
        }
        case 0x100B: {  // IsExternalTitleDatabaseInitialized
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

// ---- o que este aparelho nao tem ----

const uint32_t ERR_UNAVAILABLE = 0xC8A12402;  // falha "indisponivel"; os jogos tratam como offline

// o primeiro handle que o jogo passou (nao o id do processo), depois das palavras normais
uint32_t passed_handle(const Request &req) {
    uint32_t at = 1 + req.normal_count(), end = at + (req.header() & 0x3F);
    while (at < end && at < 63) {
        uint32_t d = req.in[at];
        if ((d & 0xE) != 0 || (d & 0x20)) {  // buffer ou id do processo
            at += 2;
            continue;
        }
        return req.in[at + 1];
    }
    return 0;
}

struct Ac : Service {
    Ac() : Service("ac:u") {}
    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001: {  // CreateDefaultConfig -> 0x200 bytes, buffer estatico
            static const uint8_t config[0x200] = {0};
            Request::Response r = req.reply(1, 2);
            req.push_static_buffer(r, 0, config, sizeof(config));
            break;
        }
        case 0x0004: {  // ConnectAsync(processo, evento, config): falha, que o evento do jogo informa
            std::shared_ptr<kernel::Event> e = kernel::get<kernel::Event>(passed_handle(req));
            if (e) e->signal();
            req.reply(1, 0);
            break;
        }
        case 0x0005:  // GetConnectResult -> falhou
            req.reply(1, 0, ERR_UNAVAILABLE);
            break;
        case 0x000C:    // GetWifiStatus -> sem conexao
        case 0x003E: {  // IsConnected -> nao
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x0040:  // SetClientVersion
            req.reply(1, 0);
            break;
        default:
            LOG("ac: comando %#06x%s", req.id(), args_of(req).c_str());
            req.reply(1, 0);
        }
    }
};

struct Unavailable : Service {
    explicit Unavailable(const std::string &n) : Service(n) {}
    void handle(Request &req) override {
        LOG("%s: comando %#06x%s (indisponivel aqui)", name.c_str(), req.id(), args_of(req).c_str());
        if (req.id() == 0x0001) req.reply(1, 0);  // Initialize
        else req.reply(1, 0, ERR_UNAVAILABLE);
    }
};

const uint16_t NDM_COMMANDS[][2] = {{0x0001, 0}, {0x0002, 0}, {0x0006, 0}, {0x0007, 0}, {0x0008, 0},
                                    {0x0009, 0}, {0x0014, 0}, {0x0015, 0}, {0x0016, 1}};
const uint16_t NIM_COMMANDS[][2] = {{0x0021, 0}, {0x0022, 0}};
const uint16_t BOSS_COMMANDS[][2] = {
    {0x0001, 0}, {0x0002, 0}, {0x0003, 0}, {0x0004, 1}, {0x0005, 0}, {0x0006, 0}, {0x0007, 1}, {0x0008, 0},
    {0x0009, 0}, {0x000A, 1}, {0x000B, 0}, {0x000C, 0}, {0x000D, 0}, {0x000E, 0}, {0x000F, 0}, {0x0010, 2},
    {0x0011, 2}, {0x0012, 2}, {0x0013, 2}, {0x0014, 0}, {0x0015, 0}, {0x0016, 1}, {0x0017, 0}, {0x0018, 0},
    {0x0019, 1}, {0x001A, 1}, {0x001B, 1}, {0x001C, 0}, {0x001D, 0}, {0x001E, 0}, {0x0020, 3}, {0x0021, 3},
    {0x0022, 3}, {0x0023, 1}, {0x0024, 1}, {0x0025, 0}, {0x0026, 0}, {0x0027, 0}, {0x0028, 2}, {0x0029, 0},
    {0x002A, 1}, {0x002B, 0}, {0x002C, 1}, {0x002D, 2}, {0x002E, 1}, {0x002F, 0}, {0x0030, 2}, {0x0031, 0},
    {0x0033, 0}, {0x0034, 1}, {0x0035, 0}, {0x0036, 0}, {0x0037, 0}};

void register_all_names(const char *const *names, size_t n, const std::shared_ptr<Service> &s) {
    for (size_t i = 0; i < n; i++) register_service(names[i], s);
}

}  // namespace

void register_system() {
    static const char *cfg[] = {"cfg:u", "cfg:s", "cfg:i"};
    register_all_names(cfg, COUNT_OF(cfg), std::make_shared<Cfg>());
    static const char *ptm[] = {"ptm:u", "ptm:play", "ptm:gets", "ptm:sysm", "ptm:s"};
    register_all_names(ptm, COUNT_OF(ptm), std::make_shared<Ptm>());
    static const char *hid[] = {"hid:USER", "hid:SPVR"};
    register_all_names(hid, COUNT_OF(hid), std::make_shared<Hid>());
    static const char *frd[] = {"frd:u", "frd:a"};
    register_all_names(frd, COUNT_OF(frd), std::make_shared<Frd>());
    static const char *cecd[] = {"cecd:u", "cecd:s"};
    register_all_names(cecd, COUNT_OF(cecd), std::make_shared<Cecd>());
    register_service("am:app", std::make_shared<AmApp>());
    register_service("ssl:C", std::make_shared<SslC>());
    register_service("ndm:u", std::make_shared<Stub>("ndm:u", NDM_COMMANDS, COUNT_OF(NDM_COMMANDS)));
    register_service("nim:aoc", std::make_shared<Stub>("nim:aoc", NIM_COMMANDS, COUNT_OF(NIM_COMMANDS)));
    std::shared_ptr<Service> boss = std::make_shared<Stub>("boss", BOSS_COMMANDS, COUNT_OF(BOSS_COMMANDS));
    register_service("boss:U", boss);
    register_service("boss:P", boss);
    static const char *ac[] = {"ac:u", "ac:i"};
    register_all_names(ac, COUNT_OF(ac), std::make_shared<Ac>());
    static const char *offline[] = {"soc:U", "http:C", "cam:u", "nfc:u", "ir:USER", "hid:QTM", "gsp::Lcd", "boss:M"};
    for (size_t i = 0; i < COUNT_OF(offline); i++) register_service(offline[i], std::make_shared<Unavailable>(offline[i]));
}

}  // namespace hle
