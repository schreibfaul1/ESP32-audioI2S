
#include "psram_unique_ptr.hpp"
#include <cstdint>
#include <cstdio>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <inttypes.h>
#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#pragma once

class IDFFile {
  private:
    FILE*        m_file = nullptr;
    ps_ptr<char> m_name;
    ps_ptr<char> m_path;
    ps_ptr<char> m_base_path;

  public:
    IDFFile() = default;
    IDFFile(const IDFFile&) = delete;
    IDFFile& operator=(const IDFFile&) = delete;

    ~IDFFile() { close(); }

    bool open(const char* base_path, const char* path, const char* mode = "rb") {
        close();
        m_base_path.copy_from(base_path);
        ps_ptr<char> complete_path = base_path;
        complete_path.append(path);
        m_file = fopen(complete_path.c_get(), mode);
        m_path.copy_from(path);
        m_name = m_path.substr(m_path.last_index_of("/") + 1);
        return m_file != nullptr;
    }

    size_t write(const uint8_t* data, size_t len) {
        if (!m_file) return 0;
        return fwrite(data, 1, len, m_file);
    }

    size_t read(uint8_t* data, size_t len) {
        if (!m_file) return 0;
        return fread(data, 1, len, m_file);
    }

    void close() {
        if (m_file) {
            fclose(m_file);
            m_file = nullptr;
        }
    }

    explicit operator bool() const { return m_file != nullptr; }

    bool valid() const { return m_file != nullptr; }

    size_t size() {
        if (!m_file) return 0;

        long current = ftell(m_file);
        if (current < 0) return 0;

        if (fseek(m_file, 0, SEEK_END) != 0) return 0;

        long len = ftell(m_file);

        fseek(m_file, current, SEEK_SET);

        return (len < 0) ? 0 : (size_t)len;
    }

    int read() {
        if (!m_file) return -1;
        return fgetc(m_file);
    }

    size_t position() {
        if (!m_file) return 0;
        long pos = ftell(m_file);
        return (pos < 0) ? 0 : (size_t)pos;
    }

    bool seek(size_t pos) {
        if (!m_file) return false;
        return fseek(m_file, (long)pos, SEEK_SET) == 0;
    }

    ps_ptr<char> name() { return m_name; }

    ps_ptr<char> path() { return m_path; }

    bool fileExists(const char* path) {
        struct stat st;
        return stat(path, &st) == 0;
    }
};
