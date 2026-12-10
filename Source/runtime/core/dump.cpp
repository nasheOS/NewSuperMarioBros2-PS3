#include "dump.h"
#include "log.h"

namespace {
const uint32_t MEDIA = 0x200;

bool blz_decompress(std::vector<uint8_t> &data, std::string *why) {
    if (data.size() < 8) {
        *why = "code pequeno demais";
        return false;
    }
    uint32_t top_bottom = le32(&data[data.size() - 8]), orig_bottom = le32(&data[data.size() - 4]);
    uint32_t top = top_bottom & 0xFFFFFF, bottom = top_bottom >> 24;
    if (bottom < 8 || bottom > 11 || top < bottom || top > data.size()) {
        *why = "rodape BLZ invalido";
        return false;
    }
    size_t size = data.size();
    size_t total = size + orig_bottom;
    data.resize(total);
    uint8_t *out = &data[0];
    size_t dest = total, src = size - bottom, end = size - top;
    while (src > end) {
        uint8_t flags = out[--src];
        for (int i = 0; i < 8; i++) {
            if (((flags << i) & 0x80) == 0) {
                if (dest - end < 1 || src - end < 1) {
                    *why = "BLZ: literal fora dos limites";
                    return false;
                }
                out[--dest] = out[--src];
            } else {
                if (src - end < 2) {
                    *why = "BLZ: par fora dos limites";
                    return false;
                }
                uint32_t hi = out[--src];
                uint32_t lo = out[--src];
                size_t offset = (((hi & 0x0F) << 8) | lo) + 3;
                size_t n = ((hi >> 4) & 0x0F) + 3;
                if (n > dest - end || dest + offset > total) {
                    *why = "BLZ: copia invalida";
                    return false;
                }
                size_t from = dest + offset;
                for (size_t k = 0; k < n; k++) out[--dest] = out[--from];
            }
            if (src <= end) break;
        }
    }
    return true;
}
}  // namespace

bool Dump::open(const std::string &path, std::string *why) {
    if (!file_.open_read(path)) {
        *why = "nao abriu " + path;
        return false;
    }
    uint8_t h[0x200];
    base_ = 0;
    if (file_.read_at(0, h, 0x200) != 0x200) {
        *why = "arquivo curto";
        return false;
    }
    if (!memcmp(h + 0x100, "NCSD", 4)) base_ = uint64_t(le32(h + 0x120)) * MEDIA;
    if (file_.read_at(base_, h, 0x200) != 0x200 || memcmp(h + 0x100, "NCCH", 4)) {
        *why = "NCCH nao encontrado";
        return false;
    }
    if (!(h[0x18F] & 4)) {
        *why = "particao criptografada (use um dump descriptografado)";
        return false;
    }
    program_id = le64(h + 0x118);
    product.assign((const char *)h + 0x150, strnlen((const char *)h + 0x150, 16));
    exheader.resize(0x800);
    file_.read_at(base_ + 0x200, &exheader[0], 0x800);
    uint64_t exefs = uint64_t(le32(h + 0x1A0)) * MEDIA, romfs = uint64_t(le32(h + 0x1B0)) * MEDIA;
    uint8_t eh[0x200];
    file_.read_at(base_ + exefs, eh, 0x200);
    for (int i = 0; i < 8; i++) {
        const char *raw = (const char *)eh + i * 16;
        std::string name(raw, strnlen(raw, 8));
        if (name.empty()) continue;
        uint32_t off = le32(eh + i * 16 + 8), size = le32(eh + i * 16 + 12);
        std::vector<uint8_t> blob(size);
        if (size) file_.read_at(base_ + exefs + 0x200 + off, &blob[0], size);
        if (name == ".code") {
            if (exheader[0x0D] & 1) {
                if (!blz_decompress(blob, why)) return false;
            }
            code.swap(blob);
        } else {
            this->exefs[name].swap(blob);  // `exefs` local e o deslocamento da secao
        }
    }
    // RomFS: cabecalho IVFC; o nivel 3 comeca alinhado ao bloco dele depois do hash mestre
    uint8_t iv[0x60];
    file_.read_at(base_ + romfs, iv, 0x60);
    if (memcmp(iv, "IVFC", 4)) {
        *why = "RomFS sem IVFC";
        return false;
    }
    uint32_t master = le32(iv + 8);
    uint64_t lvl3_size = le64(iv + 0x0C + 2 * 0x18 + 8);
    uint32_t block = 1u << le32(iv + 0x0C + 2 * 0x18 + 16);
    uint64_t lvl3 = (0x60 + uint64_t(master) + block - 1) & ~uint64_t(block - 1);
    romfs_offset = base_ + romfs + lvl3;
    romfs_size = lvl3_size;
    LOG("dump: %s, titulo %016llX, code %u bytes, RomFS nivel 3 em %llX (%llu bytes)", product.c_str(),
        (unsigned long long)program_id, unsigned(code.size()), (unsigned long long)romfs_offset,
        (unsigned long long)romfs_size);
    return true;
}

uint32_t Dump::read_romfs(uint64_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= romfs_size) return 0;
    if (offset + len > romfs_size) len = uint32_t(romfs_size - offset);
    os::Lock lk(lock_);
    return file_.read_at(romfs_offset + offset, dst, len);
}

bool Dump::romfs_file(const std::string &path, std::vector<uint8_t> &out) {
    uint8_t head[0x28];
    if (read_romfs(0, head, 0x28) != 0x28) return false;
    uint32_t dm_off = le32(head + 0x0C), dm_len = le32(head + 0x10), fm_off = le32(head + 0x1C), fm_len = le32(head + 0x20);
    uint32_t data_off = le32(head + 0x24);
    std::vector<uint8_t> dm(dm_len), fm(fm_len);
    read_romfs(dm_off, &dm[0], dm_len);
    read_romfs(fm_off, &fm[0], fm_len);
    const uint32_t NONE = 0xFFFFFFFFu;
    uint32_t dir = 0;
    size_t start = 1;
    for (;;) {
        size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (slash == std::string::npos) {  // arquivo
            for (uint32_t f = le32(&dm[dir + 12]); f != NONE; f = le32(&fm[f + 4])) {
                uint32_t nl = le32(&fm[f + 0x1C]);
                std::string name;
                for (uint32_t k = 0; k + 1 < nl; k += 2) name.push_back(char(fm[f + 0x20 + k]));
                if (name == part) {
                    uint64_t off = le64(&fm[f + 8]), size = le64(&fm[f + 16]);
                    out.resize(size_t(size));
                    return size == 0 || read_romfs(data_off + off, &out[0], uint32_t(size)) == size;
                }
            }
            return false;
        }
        bool found = false;
        for (uint32_t d = le32(&dm[dir + 8]); d != NONE; d = le32(&dm[d + 4])) {
            uint32_t nl = le32(&dm[d + 0x14]);
            std::string name;
            for (uint32_t k = 0; k + 1 < nl; k += 2) name.push_back(char(dm[d + 0x18 + k]));
            if (name == part) {
                dir = d;
                found = true;
                break;
            }
        }
        if (!found) return false;
        start = slash + 1;
    }
}

Dump &dump() {
    static Dump d;
    return d;
}

// ---- DLC (CIA em claro). CIA e TMD em big-endian, NCCH e IVFC em little-endian (3dbrew: CIA, TMD, Ticket, NCCH) ----
namespace {
uint16_t be16(const uint8_t *p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t *p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t *p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
uint64_t align64(uint64_t x) { return (x + 63) & ~uint64_t(63); }
uint32_t sig_size(uint32_t type) {  // assinatura + preenchimento
    switch (type) {
    case 0x10003: return 0x200 + 0x3C;
    case 0x10004: return 0x100 + 0x3C;
    case 0x10005: return 0x3C + 0x40;
    default: return 0;
    }
}
}  // namespace

bool DlcPackage::open(const std::string &path, std::string *why) {
    if (!file_.open_read(path)) {
        *why = "nao abriu " + path;
        return false;
    }
    uint8_t h[0x20];
    if (file_.read_at(0, h, 0x20) != 0x20) {
        *why = "arquivo curto";
        return false;
    }
    uint64_t hdr = le32(h), cert = le32(h + 8), tik = le32(h + 12), tmd = le32(h + 16);
    uint64_t tik_off = align64(align64(hdr) + cert), tmd_off = align64(tik_off + tik), pos = align64(tmd_off + tmd);
    std::vector<uint8_t> t((size_t)tik), m((size_t)tmd);
    if (!tik || !tmd || file_.read_at(tik_off, &t[0], uint32_t(tik)) != tik || file_.read_at(tmd_off, &m[0], uint32_t(tmd)) != tmd) {
        *why = "cabecalho do CIA invalido";
        return false;
    }
    uint32_t ts = sig_size(be32(&t[0])), ms = sig_size(be32(&m[0]));
    if (!ts || !ms || 4 + ts + 0xA8 > tik || 4 + ms + 0xC4 + 64 * 36 > tmd) {
        *why = "assinatura do ticket ou do TMD desconhecida";
        return false;
    }
    const uint8_t *tb = &t[4 + ts], *mb = &m[4 + ms];
    ticket_id = be64(tb + 0x90);
    title_id = be64(mb + 0x4C);
    title_type = be32(mb + 0x54);
    version = be16(mb + 0x9C);
    uint32_t count = be16(mb + 0x9E);
    const uint8_t *chunk = mb + 0xC4 + 64 * 36;
    if (chunk + 48 * count > &m[0] + m.size()) {
        *why = "TMD curto";
        return false;
    }
    for (uint32_t k = 0; k < count; k++, chunk += 48) {
        DlcContent c;
        c.id = be32(chunk);
        c.index = be16(chunk + 4);
        c.type = be16(chunk + 6);
        c.size = be64(chunk + 8);
        c.romfs_offset = c.romfs_size = 0;
        uint8_t n[0x200];
        if (file_.read_at(pos, n, 0x200) != 0x200 || memcmp(n + 0x100, "NCCH", 4)) {
            *why = "conteudo sem NCCH";
            return false;
        }
        if ((c.type & 1) || !(n[0x18F] & 4)) {
            *why = "DLC criptografada: rode Tools\\dlc_decrypt.py com as chaves do seu 3DS";
            return false;
        }
        uint64_t romfs = uint64_t(le32(n + 0x1B0)) * MEDIA;
        if (romfs && le32(n + 0x1B4)) {
            uint8_t iv[0x60];
            file_.read_at(pos + romfs, iv, 0x60);
            if (memcmp(iv, "IVFC", 4)) {
                *why = "RomFS da DLC sem IVFC";
                return false;
            }
            uint32_t master = le32(iv + 8);
            uint32_t block = 1u << le32(iv + 0x0C + 2 * 0x18 + 16);
            c.romfs_offset = pos + romfs + ((0x60 + uint64_t(master) + block - 1) & ~uint64_t(block - 1));
            c.romfs_size = le64(iv + 0x0C + 2 * 0x18 + 8);
        }
        total_size += c.size;
        contents.push_back(c);
        pos += c.size;
    }
    ok = true;
    return true;
}

const DlcContent *DlcPackage::content(uint32_t index) const {
    for (size_t i = 0; i < contents.size(); i++)
        if (contents[i].index == index) return &contents[i];
    return nullptr;
}

uint32_t DlcPackage::read_romfs(const DlcContent &c, uint64_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= c.romfs_size) return 0;
    if (offset + len > c.romfs_size) len = uint32_t(c.romfs_size - offset);
    os::Lock lk(lock_);
    return file_.read_at(c.romfs_offset + offset, dst, len);
}

DlcPackage &dlc() {
    static DlcPackage d;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::string p = os::join(os::data_dir(), "data\\dlc\\NSMB2-EUR-DLC.cia"), why;
        if (!os::exists(p)) {
            LOG("dlc: %s ausente; o Coin Rush fica so com os pacotes do jogo", p.c_str());
        } else if (!d.open(p, &why)) {
            d.ok = false;
            d.contents.clear();
            LOG("dlc: %s: %s", p.c_str(), why.c_str());
        } else if ((d.title_id & 0xFFFFFFFFull) != (dump().program_id & 0xFFFFFFFFull) || (d.title_id >> 32) != 0x0004008Cu) {
            d.ok = false;
            LOG("dlc: titulo %016llX nao e a DLC deste jogo", (unsigned long long)d.title_id);
        } else {
            LOG("dlc: titulo %016llX v%u, %u conteudos (%llu bytes)", (unsigned long long)d.title_id, d.version,
                unsigned(d.contents.size()), (unsigned long long)d.total_size);
        }
    }
    return d;
}

void open_game_dump() {
    const char *names[] = {"data\\NSMB2-EUR.cxi", "data\\New Super Mario Bros. 2 (Europe).3ds", "NSMB2-EUR.cxi"};
    std::string why, tried;
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        std::string p = os::join(os::data_dir(), names[i]);
        if (!os::exists(p)) {
            tried += " " + p;
            continue;
        }
        if (dump().open(p, &why)) {
            if (dump().program_id != 0x000400000007AF00ull)
                fatal("o jogo em %s nao e o New Super Mario Bros. 2 europeu (titulo %016llX)", p.c_str(),
                      (unsigned long long)dump().program_id);
            if (dump().code.size() != 0x503000) fatal("tamanho do .code inesperado: %u", unsigned(dump().code.size()));
            return;
        }
        fatal("%s: %s", p.c_str(), why.c_str());
    }
    fatal("jogo nao encontrado (procurado em:%s)", tried.c_str());
}
