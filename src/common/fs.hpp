
#include "psram_unique_ptr.hpp"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <inttypes.h>
#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <cstdio>
#include <cstdint>
#include <sys/stat.h>

#pragma once

class IDFFile {
private:
    FILE* m_file = nullptr;

public:
    IDFFile() = default;

    ~IDFFile() {
        close();
    }

    bool open(const char* path, const char* mode = "rb") {
        close();
        m_file = fopen(path, mode);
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

    explicit operator bool() const {
        return m_file != nullptr;
    }

    bool valid() const {
        return m_file != nullptr;
    }
};

bool fileExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}