// fs:USER. Portado de runtime/src/hle/fs.cpp do Clockwork (MIT, (c) 2026 watchmakerers) com os patches do NSMB2
// Recompiled (MIT, Okxmir: tools/prepare_runtime.py filesystem(), src/save_storage.cpp): ExeFS pelo SelfNCCH,
// arquivo de Mii, metadados do formato do save e backup antes de formatar. Pastas na pasta de dados do port:
// save\, save-backups\, extdata\, sdmc\ (no Xbox, game:\...).
#include "service.h"
#include "../core/dump.h"
#include "../core/log.h"
#include "../core/os.h"

namespace hle {
namespace {

const uint32_t ERR_FILE_NOT_FOUND = 0xC8804470;
const uint32_t ERR_PATH_NOT_FOUND = 0xC8804478;
const uint32_t ERR_NOT_FORMATTED = 0xC8A04554;
const uint32_t ERR_ALREADY_EXISTS = 0xC82044BE;
const uint32_t ERR_DIR_ALREADY_EXISTS = 0xC82044B9;
const uint32_t ERR_ARCHIVE_NOT_FOUND = 0xC8804465;
const uint32_t ERR_UNSUPPORTED = 0xE0C04702;
const uint32_t ERR_EXTDATA_NOT_FOUND = 0xC8A04478;

enum ArchiveId {
    SELF_NCCH = 0x00000003,
    SAVE_DATA = 0x00000004,
    EXT_SAVE_DATA = 0x00000006,
    SHARED_EXT_SAVE_DATA = 0x00000007,
    SYSTEM_SAVE_DATA = 0x00000008,
    SDMC = 0x00000009,
    NCCH = 0x2345678A,
};
enum PathType { PATH_INVALID = 0, PATH_EMPTY = 1, PATH_BINARY = 2, PATH_ASCII = 3, PATH_UTF16 = 4 };

const uint32_t PLAY_COINS_EXTDATA = 0xF000000B;
const char *FORMAT_NAME = ".nsmb2-archive-format";

struct Path {
    uint32_t type;
    std::vector<uint8_t> data;
    std::string text() const {
        std::string s;
        if (type == PATH_ASCII) {
            for (size_t i = 0; i < data.size(); i++)
                if (data[i]) s.push_back(char(data[i]));
        } else if (type == PATH_UTF16) {
            for (size_t i = 0; i + 1 < data.size(); i += 2) {
                uint16_t c = uint16_t(data[i] | (data[i + 1] << 8));
                if (!c) break;
                s.push_back(c < 0x80 ? char(c) : '_');
            }
        }
        return s;
    }
};

Path read_path(uint32_t type, uint32_t size, uint32_t addr) {
    Path p;
    p.type = type;
    p.data.assign(mem::ptr(addr), mem::ptr(addr) + size);
    return p;
}

// caminho do jogo dentro de `root`, recusando o que escaparia dela
bool host_path(const std::string &root, const Path &p, std::string *out) {
    std::string result = root, text = p.text();
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('/', start);
        if (end == std::string::npos) end = text.size();
        std::string part = text.substr(start, end - start);
        if (part == "..") return false;
        if (!part.empty() && part != ".") result = os::join(result, part);
        start = end + 1;
    }
    *out = result;
    return true;
}

std::string data_path(const char *sub) { return os::join(os::data_dir(), sub); }
std::string save_root() { return data_path("save"); }
std::string secure_value_path(uint32_t slot) {
    char name[48];
    _snprintf(name, sizeof(name), "save_secure_value_%u.bin", slot);
    return os::join(os::data_dir(), name);
}

// ---- metadados do formato do save (save_storage.cpp do NSMB2 Recompiled) ----
bool read_save_format(uint32_t out[4]) {
    std::vector<uint8_t> raw;
    if (!os::read_file(os::join(save_root(), FORMAT_NAME), raw) || raw.size() != 16) return false;
    for (int i = 0; i < 4; i++) out[i] = le32(&raw[i * 4]);
    return out[3] <= 1;
}

void write_format(const std::string &dir, const uint32_t format[4]) {
    uint8_t raw[16];
    for (int i = 0; i < 4; i++) put32(raw + i * 4, format[i]);
    std::string staged = os::join(dir, ".nsmb2-archive-format.pending");
    if (!os::write_file(staged, raw, 16)) fatal("nao foi possivel gravar o formato do save");
    os::remove_file(os::join(dir, FORMAT_NAME));
    os::rename_path(staged, os::join(dir, FORMAT_NAME));
}

std::string snapshot_dir(const char *prefix) {
    std::string parent = data_path("save-backups");
    os::make_dirs(parent);
#if defined(_PS3)
    os::CalendarTime st; os::local_time(&st);
#else
    SYSTEMTIME st; GetLocalTime(&st);
#endif
    for (int suffix = 0; suffix < 100; suffix++) {
        char name[80];
#if defined(_PS3)
        _snprintf(name, sizeof(name), "%s%04d%02d%02d-%02d%02d%02d-%d", prefix, st.year, st.month, st.day, st.hour,
                  st.minute, st.second, suffix);
#else
        _snprintf(name, sizeof(name), "%s%04u%02u%02u-%02u%02u%02u-%d", prefix, st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond, suffix);
#endif
        std::string p = os::join(parent, name);
        if (!os::exists(p) && os::make_dirs(p)) return p;
    }
    fatal("nao foi possivel reservar uma pasta de backup do save");
}

void format_save(const uint32_t format[4]) {
    std::string save = save_root();
    if (os::is_dir(save) && !os::exists(os::join(save, FORMAT_NAME))) {
        write_format(save, format);
        LOG("fs: metadados de formato gravados para o save existente");
        return;
    }
    if (os::exists(save)) {
        std::string previous = os::join(snapshot_dir(""), "save");
        os::rename_path(save, previous);
        LOG("fs: save anterior movido para %s", previous.c_str());
    }
    os::make_dirs(save);
    write_format(save, format);
    for (uint32_t slot = 0; slot < 8; slot++) os::remove_file(secure_value_path(slot));
    LOG("fs: save formatado em %s", save.c_str());
}

// ---- arquivos ----
struct File : Service {
    bool romfs, read_only;
    const std::vector<uint8_t> *exefs;
    const DlcContent *dlc_romfs;  // RomFS de um conteudo da DLC
    os::File host;
    std::string path;
    File() : Service("fs file"), romfs(false), read_only(false), exefs(nullptr), dlc_romfs(nullptr) {}

    uint64_t size() {
        if (dlc_romfs) return dlc_romfs->romfs_size;
        if (romfs) return dump().romfs_size;
        if (exefs) return exefs->size();
        return host.size();
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0802: {  // Read(offset, tamanho) -> lidos
            uint64_t offset = uint64_t(req.arg(0)) | (uint64_t(req.arg(1)) << 32);
            uint32_t len = req.arg(2), dest = req.arg(4);
            uint64_t got = 0, t0 = os::now_ns();
            if (dlc_romfs) {
                got = dlc().read_romfs(*dlc_romfs, offset, mem::ptr(dest), len);
            } else if (romfs) {
                got = dump().read_romfs(offset, mem::ptr(dest), len);
            } else if (exefs) {
                got = offset >= exefs->size() ? 0 : std::min<uint64_t>(len, exefs->size() - offset);
                if (got) memcpy(mem::ptr(dest), &(*exefs)[size_t(offset)], size_t(got));
            } else {
                got = host.read_at(offset, mem::ptr(dest), len);
            }
            fs_reads++, fs_read_bytes += got, fs_read_ns += os::now_ns() - t0;
            LOG_IPC("fs Read %s %#llx+%#x -> %#llx", romfs ? "romfs" : "arquivo", (unsigned long long)offset, len,
                    (unsigned long long)got);
            uint32_t desc = req.arg(3);
            Request::Response r = req.reply(2, 2);
            r.push(uint32_t(got));
            r.push(desc);
            r.push(dest);
            break;
        }
        case 0x0803: {  // Write(offset, tamanho, flush) -> gravados
            uint64_t offset = uint64_t(req.arg(0)) | (uint64_t(req.arg(1)) << 32);
            uint32_t len = req.arg(2), desc = req.arg(4), src = req.arg(5);
            if (romfs || read_only || exefs) {
                req.reply(1, 0, ERR_UNSUPPORTED);
                break;
            }
            uint32_t done = host.write_at(offset, mem::ptr(src), len);
            if (req.arg(3) & 1) host.flush();
            Request::Response r = req.reply(2, 2);
            r.push(done);
            r.push(desc);
            r.push(src);
            break;
        }
        case 0x0804: {
            Request::Response r = req.reply(3, 0);
            r.push64(size());
            break;
        }
        case 0x0805: {
            uint64_t n = uint64_t(req.arg(0)) | (uint64_t(req.arg(1)) << 32);
            if (romfs || read_only || exefs) {
                req.reply(1, 0, ERR_UNSUPPORTED);
                break;
            }
            host.set_size(n);
            req.reply(1, 0);
            break;
        }
        case 0x0808:
            host.close();
            req.reply(1, 0);
            break;
        case 0x0809:
            host.flush();
            req.reply(1, 0);
            break;
        case 0x080A:
            req.reply(1, 0);
            break;
        case 0x080B: {
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x080C: {  // OpenLinkFile
            Request::Response r = req.reply(1, 2);
            std::shared_ptr<File> self = std::static_pointer_cast<File>(shared_from_this());
            r.push_handle(kernel::add_handle(std::make_shared<kernel::Session>(self)), true);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

struct Directory : Service {
    std::vector<os::DirEntry> entries;
    size_t next;
    Directory() : Service("fs directory"), next(0) {}

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0801: {  // Read(quantidade) -> entradas de 0x228 bytes
            uint32_t count = req.arg(0), desc = req.arg(1), dest = req.arg(2), n = 0;
            for (; n < count && next < entries.size(); n++, next++) {
                uint8_t *e = mem::ptr(dest + n * 0x228);
                memset(e, 0, 0x228);
                const os::DirEntry &en = entries[next];
                for (size_t i = 0; i < en.name.size() && i < 0x105; i++) e[i * 2] = uint8_t(en.name[i]);
                size_t dot = en.name.find_last_of('.');
                std::string stem = dot == std::string::npos ? en.name : en.name.substr(0, dot);
                std::string ext = dot == std::string::npos ? std::string() : en.name.substr(dot + 1);
                for (size_t i = 0; i < 8 && i < stem.size(); i++) e[0x20C + i] = uint8_t(toupper((unsigned char)stem[i]));
                for (size_t i = 0; i < 3 && i < ext.size(); i++) e[0x215 + i] = uint8_t(toupper((unsigned char)ext[i]));
                e[0x219] = 1;
                e[0x21B] = en.dir ? 1 : 0;
                put64(e + 0x220, en.dir ? 0 : en.size);
            }
            Request::Response r = req.reply(2, 2);
            r.push(n);
            r.push(desc);
            r.push(dest);
            break;
        }
        case 0x0802:
            req.reply(1, 0);
            break;
        default:
            unimplemented(*this, req);
        }
    }
};

struct Archive {
    uint32_t id;
    std::string root;  // vazio: RomFS/ExeFS do jogo
    std::string image; // arquivo unico (Mii)
    bool dlc;          // NCCH da DLC: o caminho do arquivo escolhe o conteudo
};

void create_play_coins(const std::string &root) {
    std::string file = os::join(root, "gamecoin.dat");
    if (os::exists(file)) return;
    os::make_dirs(root);
    uint8_t raw[20] = {0};
    put32(raw, 0x4F00);
    put16(raw + 4, 42);
    put16(raw + 6, 0);
    put32(raw + 8, 0);
    put32(raw + 12, 0);
    put16(raw + 16, 2014);
    raw[18] = 12;
    raw[19] = 29;
    os::write_file(file, raw, sizeof(raw));
}

struct FsUser : Service {
    std::map<uint64_t, Archive> archives;
    uint64_t next_archive;
    FsUser() : Service("fs:USER"), next_archive(1) {}

    std::string extdata_root(uint32_t low, uint32_t high) {
        char name[24];
        _snprintf(name, sizeof(name), "%08x%08x", high, low);
        return os::join(data_path("extdata"), name);
    }

    uint32_t open_archive(uint32_t id, const Path &path, Archive *out) {
        out->id = id;
        out->root.clear();
        out->image.clear();
        out->dlc = false;
        switch (id) {
        case NCCH: {
            uint64_t title = path.data.size() >= 8 ? le64(&path.data[0]) : 0;
            if ((title >> 32) == 0x0004008Cu) {  // DLC: caminho {titulo, midia, reservado}
                DlcPackage &d = dlc();
                bool found = d.ok && title == d.title_id;
                LOG("fs: DLC %016llX aberta pelo jogo -> %s", (unsigned long long)title, found ? "ok" : "nao encontrada");
                if (!found) return ERR_ARCHIVE_NOT_FOUND;
                out->dlc = true;
                return kernel::RESULT_OK;
            }
            if (title == 0x0004009B00010202ull) {  // arquivo de Mii (gerado no PC, opcional)
                std::string image = data_path("data\\mii.romfs");
                if (!os::exists(image)) {
                    LOG("fs: arquivo de Mii ausente (%s)", image.c_str());
                    return ERR_ARCHIVE_NOT_FOUND;
                }
                out->image = image;
                return kernel::RESULT_OK;
            }
            if (title != dump().program_id) return ERR_ARCHIVE_NOT_FOUND;
            return kernel::RESULT_OK;
        }
        case SELF_NCCH:
            return kernel::RESULT_OK;
        case SAVE_DATA:
            if (!os::is_dir(save_root())) return ERR_NOT_FORMATTED;
            out->root = save_root();
            return kernel::RESULT_OK;
        case EXT_SAVE_DATA: {
            uint32_t w[3] = {0, 0, 0};
            for (int i = 0; i < 3 && size_t(i * 4 + 4) <= path.data.size(); i++) w[i] = le32(&path.data[i * 4]);
            std::string root = extdata_root(w[1], w[2]);
            if (!os::is_dir(root)) return ERR_EXTDATA_NOT_FOUND;
            out->root = root;
            return kernel::RESULT_OK;
        }
        case SDMC: {
            std::string root = data_path("sdmc");
            os::make_dirs(root);
            out->root = root;
            return kernel::RESULT_OK;
        }
        case SHARED_EXT_SAVE_DATA: {
            uint32_t ext_id = path.data.size() >= 8 ? le32(&path.data[4]) : 0;
            char name[16];
            _snprintf(name, sizeof(name), "%08x", ext_id);
            std::string root = os::join(os::join(data_path("extdata"), "shared"), name);
            if (ext_id == PLAY_COINS_EXTDATA) create_play_coins(root);
            if (!os::is_dir(root)) {
                LOG("fs: extdata compartilhada %08x ausente", ext_id);
                return ERR_ARCHIVE_NOT_FOUND;
            }
            out->root = root;
            return kernel::RESULT_OK;
        }
        default:
            LOG("fs: arquivo %#x (caminho tipo %u) nao suportado; respondendo nao encontrado", id, path.type);
            return ERR_ARCHIVE_NOT_FOUND;
        }
    }

    Archive *archive(uint32_t lo, uint32_t hi) {
        std::map<uint64_t, Archive>::iterator it = archives.find(uint64_t(lo) | (uint64_t(hi) << 32));
        return it == archives.end() ? nullptr : &it->second;
    }

    uint32_t open_file(const Archive &a, const Path &path, uint32_t flags, std::shared_ptr<File> *out) {
        std::shared_ptr<File> f = std::make_shared<File>();
        if (!a.image.empty()) {  // arquivo de Mii: um arquivo so, caminho binario de 20 zeros
            if (!f->host.open_read(a.image)) return ERR_FILE_NOT_FOUND;
            f->read_only = true;
            *out = f;
            return kernel::RESULT_OK;
        }
        if (a.dlc) {  // caminho binario {abertura 0 = dados do NCCH, indice do conteudo, tipo 0 = RomFS, nome do ExeFS}
            uint32_t open = path.data.size() >= 4 ? le32(&path.data[0]) : 0;
            uint32_t index = path.data.size() >= 8 ? le32(&path.data[4]) : 0;
            uint32_t kind = path.data.size() >= 12 ? le32(&path.data[8]) : 0;
            const DlcContent *c = dlc().content(index);
            LOG("fs: DLC conteudo %u (abertura %u, tipo %u) -> %s", index, open, kind,
                c && c->romfs_size && open == 0 && kind == 0 ? "RomFS" : "nao encontrado");
            if (path.type != PATH_BINARY || open != 0 || kind != 0 || !c || !c->romfs_size) return ERR_FILE_NOT_FOUND;
            f->dlc_romfs = c;
            f->read_only = true;
            *out = f;
            return kernel::RESULT_OK;
        }
        if (a.root.empty()) {
            uint32_t type = path.data.size() >= 4 ? le32(&path.data[0]) : 0;
            if (type == 2 && a.id == SELF_NCCH && path.type == PATH_BINARY && path.data.size() == 12) {
                std::string name((const char *)&path.data[4], strnlen((const char *)&path.data[4], 8));
                std::map<std::string, std::vector<uint8_t> >::const_iterator e = dump().exefs.find(name);
                if (e == dump().exefs.end()) return ERR_FILE_NOT_FOUND;
                f->exefs = &e->second;
                f->read_only = true;
                *out = f;
                return kernel::RESULT_OK;
            }
            if (type != 0) {
                LOG("fs: conteudo NCCH tipo %u nao suportado", type);
                return ERR_FILE_NOT_FOUND;
            }
            f->romfs = true;
            *out = f;
            return kernel::RESULT_OK;
        }
        std::string p;
        if (!host_path(a.root, path, &p)) return ERR_PATH_NOT_FOUND;
        bool write = (flags & 2) != 0, create = (flags & 4) != 0;
        if (!os::exists(p)) {
            if (!create) return ERR_FILE_NOT_FOUND;
            os::write_file(p, "", 0);
        }
        f->path = p;
        bool ok = write || create ? f->host.open_rw(p, false) : f->host.open_read(p);
        if (!ok) return ERR_FILE_NOT_FOUND;
        *out = f;
        return kernel::RESULT_OK;
    }

    void reply_file(Request &req, uint32_t result, const std::shared_ptr<File> &f, const char *what, const Path &path) {
        LOG_IPC("fs %s \"%s\" -> %08x", what, path.type == PATH_BINARY ? "<binario>" : path.text().c_str(), result);
        if (result != kernel::RESULT_OK) {
            req.reply(1, 0, result);
            return;
        }
        Request::Response r = req.reply(1, 2);
        r.push_handle(kernel::add_handle(std::make_shared<kernel::Session>(f)), true);
    }

    bool root_path(Archive *a, const Path &path, std::string *out) {
        return a && !a->root.empty() && host_path(a->root, path, out);
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0801:
        case 0x0861:
        case 0x0862:
            req.reply(1, 0);
            break;
        case 0x0863: {
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        case 0x080C: {  // OpenArchive
            Archive a;
            Path path = read_path(req.arg(1), req.arg(2), req.arg(4));
            uint32_t result = open_archive(req.arg(0), path, &a);
            LOG_IPC("fs OpenArchive %#x -> %08x", req.arg(0), result);
            if (result != kernel::RESULT_OK) {
                req.reply(1, 0, result);
                break;
            }
            uint64_t h = next_archive++;
            archives[h] = a;
            Request::Response r = req.reply(3, 0);
            r.push64(h);
            break;
        }
        case 0x080D:
            req.reply(1, 0);
            break;
        case 0x080E:
            archives.erase(uint64_t(req.arg(0)) | (uint64_t(req.arg(1)) << 32));
            req.reply(1, 0);
            break;
        case 0x0802: {  // OpenFile
            Archive *a = archive(req.arg(1), req.arg(2));
            Path path = read_path(req.arg(3), req.arg(4), req.arg(8));
            std::shared_ptr<File> f;
            uint32_t result = a ? open_file(*a, path, req.arg(5), &f) : kernel::RESULT_INVALID_HANDLE;
            reply_file(req, result, f, "OpenFile", path);
            break;
        }
        case 0x0803: {  // OpenFileDirectly
            Archive a;
            Path apath = read_path(req.arg(2), req.arg(3), req.arg(9));
            Path fpath = read_path(req.arg(4), req.arg(5), req.arg(11));
            uint32_t result = open_archive(req.arg(1), apath, &a);
            std::shared_ptr<File> f;
            if (result == kernel::RESULT_OK) result = open_file(a, fpath, req.arg(6), &f);
            reply_file(req, result, f, "OpenFileDirectly", fpath);
            break;
        }
        case 0x0804:
        case 0x0806:
        case 0x0807: {  // DeleteFile, DeleteDirectory, DeleteDirectoryRecursively
            Archive *a = archive(req.arg(1), req.arg(2));
            Path path = read_path(req.arg(3), req.arg(4), req.arg(6));
            std::string p;
            uint32_t result;
            if (!root_path(a, path, &p) || !os::exists(p)) {
                result = req.id() == 0x0804 ? ERR_FILE_NOT_FOUND : ERR_PATH_NOT_FOUND;
            } else {
                bool ok = req.id() == 0x0807 ? os::remove_tree(p) : (req.id() == 0x0806 ? os::remove_dir(p) : os::remove_file(p));
                result = ok ? kernel::RESULT_OK : ERR_PATH_NOT_FOUND;
            }
            req.reply(1, 0, result);
            break;
        }
        case 0x0805:
        case 0x080A: {  // RenameFile, RenameDirectory
            Archive *sa = archive(req.arg(1), req.arg(2)), *da = archive(req.arg(5), req.arg(6));
            Path src = read_path(req.arg(3), req.arg(4), req.arg(10));
            Path dst = read_path(req.arg(7), req.arg(8), req.arg(12));
            std::string sp, dp;
            uint32_t result = ERR_PATH_NOT_FOUND;
            if (root_path(sa, src, &sp) && root_path(da, dst, &dp) && os::exists(sp)) {
                if (os::exists(dp)) result = ERR_ALREADY_EXISTS;
                else result = os::rename_path(sp, dp) ? kernel::RESULT_OK : ERR_PATH_NOT_FOUND;
            }
            req.reply(1, 0, result);
            break;
        }
        case 0x0808: {  // CreateFile
            Archive *a = archive(req.arg(1), req.arg(2));
            Path path = read_path(req.arg(3), req.arg(4), req.arg(9));
            uint64_t size = uint64_t(req.arg(6)) | (uint64_t(req.arg(7)) << 32);
            std::string p;
            uint32_t result;
            if (!root_path(a, path, &p) || !os::is_dir(os::parent(p))) {
                result = ERR_PATH_NOT_FOUND;
            } else if (os::exists(p)) {
                result = ERR_ALREADY_EXISTS;
            } else {
                os::File f;
                f.open_rw(p, true);
                f.set_size(size);
                result = kernel::RESULT_OK;
            }
            LOG_IPC("fs CreateFile \"%s\" (%llu bytes) -> %08x", path.text().c_str(), (unsigned long long)size, result);
            req.reply(1, 0, result);
            break;
        }
        case 0x0809: {  // CreateDirectory
            Archive *a = archive(req.arg(1), req.arg(2));
            Path path = read_path(req.arg(3), req.arg(4), req.arg(7));
            std::string p;
            uint32_t result = !root_path(a, path, &p) ? ERR_PATH_NOT_FOUND
                              : os::exists(p)         ? ERR_DIR_ALREADY_EXISTS
                              : os::make_dir(p) ? kernel::RESULT_OK
                                                                   : ERR_PATH_NOT_FOUND;
            req.reply(1, 0, result);
            break;
        }
        case 0x080B: {  // OpenDirectory
            Archive *a = archive(req.arg(0), req.arg(1));
            Path path = read_path(req.arg(2), req.arg(3), req.arg(5));
            std::string p;
            if (!root_path(a, path, &p) || !os::is_dir(p)) {
                req.reply(1, 0, ERR_PATH_NOT_FOUND);
                break;
            }
            std::shared_ptr<Directory> d = std::make_shared<Directory>();
            std::vector<os::DirEntry> es = os::list_dir(p);
            for (size_t i = 0; i < es.size(); i++)
                if (es[i].name != FORMAT_NAME) d->entries.push_back(es[i]);
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(std::make_shared<kernel::Session>(d)), true);
            break;
        }
        case 0x0812: {
            Request::Response r = req.reply(3, 0);
            r.push64(512ull << 20);
            break;
        }
        case 0x0817:
        case 0x0818:
        case 0x0821: {
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        case 0x0851: {  // CreateExtSaveData
            os::make_dirs(extdata_root(req.arg(1), req.arg(2)));
            req.reply(1, 0);
            break;
        }
        case 0x0852:
            os::remove_tree(extdata_root(req.arg(1), req.arg(2)));
            req.reply(1, 0);
            break;
        case 0x0845: {  // GetFormatInfo
            if (req.arg(0) == SAVE_DATA) {
                uint32_t format[4];
                if (read_save_format(format)) {
                    Request::Response r = req.reply(5, 0);
                    for (int i = 0; i < 4; i++) r.push(format[i]);
                    break;
                }
                if (!os::is_dir(save_root())) {
                    req.reply(1, 0, ERR_NOT_FORMATTED);
                    break;
                }
            }
            Request::Response r = req.reply(5, 0);
            r.push(512 << 10);
            r.push(32);
            r.push(32);
            r.push(0);
            break;
        }
        case 0x0875: {  // SetThisSaveDataSecureValue
            uint8_t raw[8];
            put64(raw, req.arg(3) | (uint64_t(req.arg(4)) << 32));
            os::write_file(secure_value_path(req.arg(2)), raw, 8);
            req.reply(1, 0);
            break;
        }
        case 0x086F: {  // GetThisSaveDataSecureValue
            std::vector<uint8_t> raw;
            bool exists = os::read_file(secure_value_path(req.arg(0)), raw) && raw.size() == 8;
            Request::Response r = req.reply(5, 0);
            r.push(exists ? 1 : 0);
            r.push(1);
            r.push64(exists ? le64(&raw[0]) : 0);
            break;
        }
        case 0x084C:  // FormatSaveData
            if (req.arg(0) == SAVE_DATA) {
                uint32_t format[4] = {req.arg(3) * 512, req.arg(4), req.arg(5), req.arg(8) & 1};
                format_save(format);
            }
            req.reply(1, 0);
            break;
        default:
            unimplemented(*this, req);
        }
    }
};

}  // namespace

void register_fs() { register_service("fs:USER", std::make_shared<FsUser>()); }

}  // namespace hle
