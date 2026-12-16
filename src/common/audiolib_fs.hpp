
#include "driver/sdmmc_default_configs.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_types.h"
#include "esp_vfs_fat.h"
#include "../psram_unique_ptr.hpp"
#include "sdmmc_cmd.h"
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

class Audio_SDMMC {
  private:
    sdmmc_card_t*                    m_card = nullptr;
    int                              m_clk_pin = -1;
    int                              m_cmd_pin = -1;
    int                              m_d0_pin = -1;
    int                              m_d1_pin = -1;
    int                              m_d2_pin = -1;
    int                              m_d3_pin = -1;
    sdmmc_host_t                     m_host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t              m_slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    esp_vfs_fat_sdmmc_mount_config_t m_mount_config;
    ps_ptr<char>                     m_base_path;

  public:
    Audio_SDMMC() = default;
    Audio_SDMMC(const Audio_SDMMC&) = delete;
    Audio_SDMMC& operator=(const Audio_SDMMC&) = delete;

    ~Audio_SDMMC() { /*close();*/ }

    void setPins(int clk, int cmd, int d0, int d1 = -1, int d2 = -1, int d3 = -1) {
        m_clk_pin = clk;
        m_cmd_pin = cmd;
        m_d0_pin = d0;
        m_d1_pin = d1;
        m_d2_pin = d2;
        m_d3_pin = d3;
        if (m_clk_pin < 0 || m_cmd_pin < 0 || m_d0_pin < 0) return;
        m_slot_config.clk = (gpio_num_t)m_clk_pin;
        m_slot_config.cmd = (gpio_num_t)m_cmd_pin;
        m_slot_config.d0 = (gpio_num_t)m_d0_pin;
        esp_rom_gpio_pad_select_gpio(m_slot_config.d0);
        gpio_set_direction(m_slot_config.d0, GPIO_MODE_INPUT);
        gpio_set_pull_mode(m_slot_config.d0, GPIO_PULLUP_ONLY);
        if (m_d1_pin < 0 || m_d2_pin < 0 || m_d3_pin < 0) return;
        m_slot_config.d1 = (gpio_num_t)m_d1_pin;
        m_slot_config.d2 = (gpio_num_t)m_d2_pin;
        m_slot_config.d3 = (gpio_num_t)m_d3_pin;
    }

    bool begin(const char* mountpoint = "/sdcard", bool mode1bit = false) {
        if (mode1bit) {
            m_slot_config.width = 1; // 1-Bit-Mode
        }
        m_base_path.copy_from(mountpoint);
        m_mount_config = {.format_if_mount_failed = false, .max_files = 5, .allocation_unit_size = 16 * 1024};
        esp_err_t err = esp_vfs_fat_sdmmc_mount(m_base_path.c_get(), &m_host, &m_slot_config, &m_mount_config, &m_card);
        if (err == ESP_OK) return true;
        return false;
    }

    const char* getMountPoint() { return m_base_path.c_get(); }
};
