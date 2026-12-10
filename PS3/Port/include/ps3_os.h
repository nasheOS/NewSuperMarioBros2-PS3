#pragma once
// Native PS3 OS adapter contract. This header deliberately does not include Win32.
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

namespace ps3os {
struct DirEntry { std::string name; bool dir; uint64_t size; };
struct File {
    int fd;
    File() : fd(-1) {}
    ~File();
    bool open_read(const std::string &path);
    bool open_rw(const std::string &path, bool create);
    bool is_open() const { return fd >= 0; }
    void close();
    uint32_t read_at(uint64_t off, void *dst, uint32_t n);
    uint32_t write_at(uint64_t off, const void *src, uint32_t n);
    uint64_t size();
    bool set_size(uint64_t n);
    void flush();
private:
    File(const File &);
    File &operator=(const File &);
};
bool exists(const std::string &path);
bool is_dir(const std::string &path);
bool make_dirs(const std::string &path);
bool remove_file(const std::string &path);
bool remove_tree(const std::string &path);
bool rename_path(const std::string &from, const std::string &to);
std::vector<DirEntry> list_dir(const std::string &path);
bool read_file(const std::string &path, std::vector<uint8_t> &out);
bool write_file(const std::string &path, const void *data, size_t n);
std::string join(const std::string &a, const std::string &b);
std::string parent(const std::string &path);
std::string data_dir();
uint64_t now_ns();
void sleep_ms(uint32_t ms);
}
