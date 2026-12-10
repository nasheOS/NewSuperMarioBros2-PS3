#pragma once
// O jogo do usuario: a particao do cartucho (data\NSMB2-EUR.cxi) ou o .3ds inteiro. Le o exheader, descomprime
// o .code (LZ reverso), guarda icone/banner/logo do ExeFS e serve o RomFS (nivel 3 do IVFC) direto do arquivo.
#include "base.h"
#include "os.h"

struct Dump {
    uint64_t program_id;
    std::string product;
    std::vector<uint8_t> exheader;  // 0x800 bytes
    std::vector<uint8_t> code;      // .code descomprimido
    std::map<std::string, std::vector<uint8_t> > exefs;  // icon, banner, logo
    uint64_t romfs_offset;  // inicio do nivel 3 no arquivo
    uint64_t romfs_size;

    Dump() : program_id(0), romfs_offset(0), romfs_size(0) {}
    bool open(const std::string &path, std::string *why);
    // le do RomFS (seguro entre threads); devolve os bytes lidos
    uint32_t read_romfs(uint64_t offset, uint8_t *dst, uint32_t len);
    // le um arquivo do RomFS pelo caminho (ex.: "/Font/MessageFont20.bcfnt")
    bool romfs_file(const std::string &path, std::vector<uint8_t> &out);

private:
    os::File file_;
    os::Mutex lock_;
    uint64_t base_;
};

Dump &dump();
// abre o jogo nos caminhos conhecidos da pasta de dados; para com mensagem se nao achar
void open_game_dump();

// DLC do usuario (data\dlc\NSMB2-EUR-DLC.cia, ja em claro por Tools\dlc_decrypt.py): conteudos do TMD e o RomFS
// (nivel 3) de cada um. Os pacotes do Coin Rush sao os conteudos 1..N; o 0 e a lista dos pacotes.
struct DlcContent {
    uint16_t index, type;
    uint32_t id;
    uint64_t size;
    uint64_t romfs_offset, romfs_size;  // nivel 3 no arquivo; 0 se o conteudo nao tem RomFS
};

struct DlcPackage {
    bool ok;
    uint64_t title_id;
    uint16_t version;
    uint32_t title_type;
    uint64_t ticket_id;
    uint64_t total_size;
    std::vector<DlcContent> contents;

    DlcPackage() : ok(false), title_id(0), version(0), title_type(0), ticket_id(0), total_size(0) {}
    bool open(const std::string &path, std::string *why);
    const DlcContent *content(uint32_t index) const;
    uint32_t read_romfs(const DlcContent &c, uint64_t offset, uint8_t *dst, uint32_t len);

private:
    os::File file_;
    os::Mutex lock_;
};

// abre a DLC na primeira chamada (data\dlc\NSMB2-EUR-DLC.cia); sem arquivo ou criptografada: ok = false
DlcPackage &dlc();
