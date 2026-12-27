#pragma once

#include <memory>
#include <limits>
#include <span>
#include <vector>
#include <deque>
#include <stddef.h>
#include <atomic>
#include <algorithm>
#include <charconv>
#include <compare>
#include <math.h>
#include <cstring>
#include "esp_psram.h"
#include "esp_heap_caps.h"

namespace {
#define ANSI_ESC_RESET   "\033[0m"
#define ANSI_ESC_BLACK   "\033[30m"
#define ANSI_ESC_RED     "\033[31m"
#define ANSI_ESC_GREEN   "\033[32m"
#define ANSI_ESC_YELLOW  "\033[33m"
#define ANSI_ESC_BLUE    "\033[34m"
#define ANSI_ESC_MAGENTA "\033[35m"
#define ANSI_ESC_CYAN    "\033[36m"
#define ANSI_ESC_WHITE   "\033[37m"
} // namespace

#ifndef PS_PTR_CLASS
    #define PS_PTR_CLASS 1

/** Auxiliary functions for using Unique Pointers in ESP32 PSRAM **/

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// PSRAM Deleter (heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   → free)
// Deleter for PSRAM

// single objekt (int -> PSRAM)
// auto pint = ps_make_unique<int>(123);
// printf("Wert: %d\n", *pint);

// single objekt (std::string -> PSRAM)
// auto pstr = ps_make_unique<std::string>("Hallo PSRAM");
// printf("String: %s\n", pstr->c_str());

// array (char-Buffer)
// auto buf = ps_make_unique<char>(256);
// std::strcpy(buf.get(), "Text im PSRAM");

// array (int-Buffer)
//  auto iarr = ps_make_unique<int>(64);
//  iarr[0] = 42

struct PsramDeleter {
    void operator()(void* ptr) const noexcept {
        if (ptr) {
            free(ptr); // PSRAM freigeben
        }
    }
};
// Allocator for standard containers, puts their storage in PSRAM.
// Small blocks (e.g. the 504-byte blocks of a std::deque) would otherwise land in internal RAM
// when they are below CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL.
// std::deque<ps_ptr<char>, ps_allocator<ps_ptr<char>>> dq;
template <typename T> struct ps_allocator {
    using value_type = T;
    ps_allocator() noexcept = default;
    template <typename U> ps_allocator(const ps_allocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) p = malloc(n * sizeof(T)); // no PSRAM or PSRAM full: fall back to the default heap
        if (!p) abort();
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) noexcept { free(p); }
    template <typename U> bool operator==(const ps_allocator<U>&) const noexcept { return true; }
    template <typename U> bool operator!=(const ps_allocator<U>&) const noexcept { return false; }
};

// create individual object in PSRAM
template <typename T, typename... Args> std::unique_ptr<T, PsramDeleter> ps_make_unique(Args&&... args) {
    // rohen Speicher im PSRAM holen
    void* raw = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) { throw std::bad_alloc(); }

    // Objekt mit placement-new konstruieren
    T* obj = new (raw) T(std::forward<Args>(args)...);

    // unique_ptr mit eigenem Deleter zurückgeben
    return std::unique_ptr<T, PsramDeleter>(obj);
}

// create an array of objects in PSRAM
template <typename T> std::unique_ptr<T[], PsramDeleter> ps_make_unique(size_t count) {
    T* raw = static_cast<T*>(heap_caps_malloc(sizeof(T) * count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!raw) {
        printf("[%s:%i]" ANSI_ESC_RED " OOM: heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   failed (%zu bytes)" ANSI_ESC_RESET "\n", __FILE__, __LINE__, sizeof(T) * count);
        return std::unique_ptr<T[], PsramDeleter>(nullptr); // kein throw
    }
    return std::unique_ptr<T[], PsramDeleter>(raw);
}

// Auxiliary function: Comparison of two strings case inensitive, only up to n characters
inline int strncasecmp_local(const char* s1, const char* s2, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char c1 = static_cast<unsigned char>(s1[i]);
        unsigned char c2 = static_cast<unsigned char>(s2[i]);
        if (tolower(c1) != tolower(c2)) return tolower(c1) - tolower(c2);
        if (c1 == '\0') break;
    }
    return 0;
}

template <typename T>
class ps_ptr {
  private:
    std::unique_ptr<T[], PsramDeleter> mem;
    size_t                             allocated_size = 0;
    char*                              name = nullptr;     // member for object name
    static inline T                    dummy{};            // For invalid accesses
    size_t                             m_fifoWrite = 0;    // fifo functionality for arrays
    size_t                             m_fifoRead = 0;     // fifo functionality for arrays
    size_t                             m_num_elements = 0; // number of elements in calloc ->  number of T elements in FIFO

  public:
    // Auxiliary function for setting the name
    void set_name(const char* new_name);

    ps_ptr() = default; // default constructor

    ~ps_ptr();

    explicit operator bool() const;

    // constructor for C-strings (only active if t == char)
    ps_ptr(const char* src);

    ps_ptr(const char* src, size_t len);

    ps_ptr(ps_ptr&& other) noexcept;

    // copy constructor (only for Char sensible, deep copy)
    ps_ptr(const ps_ptr& other);

    // 🆕 alloc constructor, e.g. ps_ptr<char>buff(1024)
    explicit ps_ptr(size_t n);

  private:
    // template for to_int8/16/32/64 and for to_uint8/16/32/64  (base 10 or 16)
    template <typename U> U to_integer(int base = 10) const;

  public:
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool alloc(std::size_t size, const char* alloc_name = nullptr, bool usePSRAM = true);
    bool alloc(const char* alloc_name = nullptr);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
     bool calloc(std::size_t num_elements, const char* alloc_name = nullptr, bool usePSRAM = true);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
     bool alloc_array(std::size_t count, const char* alloc_name = nullptr);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool calloc_array(std::size_t count, const char* alloc_name = nullptr);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void zero_mem();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void realloc(size_t new_size);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void assign(const char* src);

    // Only for T T = char: similar to strndup (max. n chars)
    void assign(const char* src, std::size_t max_len);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U>
        requires(sizeof(U) == sizeof(T))
    void copy_from(const U* src, std::size_t count, bool zeroTerminate = true);

    template <typename U>
        requires(std::is_same_v<T, char> && (std::is_same_v<U, char> || std::is_same_v<U, uint8_t>))
    size_t copy_from(const U* src);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U>
        requires(std::is_same_v<U, char> || std::is_same_v<U, uint8_t>)
    size_t copy_from_utf16(const U* src, bool is_big_endian = false);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U>
        requires(sizeof(U) == 1)
    size_t copy_from_iso8859_1(const U* src);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void urldecode();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void clone_from(const ps_ptr<T>& other);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void swap(ps_ptr<T>& other) noexcept;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void swap_with_pointer(T*& raw_ptr) noexcept;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void append(const char* suffix);

    template <typename U = T>
        requires std::is_same_v<U, char>
    void append(const char* suffix, std::size_t len);

    // example: ps_ptr<char> a="Hello "; ps_ptr<char> b="World"; a.append(b);
    template <typename U = T>
        requires std::is_same_v<U, char>
    void append(const ps_ptr<char>& other);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void push_back(char c);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void assign_vector(std::vector<char>& out);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    size_t capacity() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void reserve(size_t new_cap);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Only for T = Char: Check whether the string begins with the given prefix
    template <typename U = T>
        requires std::is_same_v<U, char>
    bool starts_with(const char* prefix) const;

    template <typename U = T>
        requires std::is_same_v<U, char>
    bool starts_with(const ps_ptr<char>& prefix) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Only for T = Char: Check whether the string ends with the given suffix
    template <typename U = T>
        requires std::is_same_v<U, char>
    bool ends_with(const char* prefix) const;

    template <typename U = T>
        requires std::is_same_v<U, char>
    bool ends_with(const ps_ptr<char>& prefix) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // case non-sensitive: starts with Prefix?
    template <typename U = T>
        requires std::is_same_v<U, char>
    bool starts_with_icase(const char* prefix) const;

    template <typename U = T>
        requires std::is_same_v<U, char>
    bool starts_with_icase(const ps_ptr<char>& prefix) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // case non-sensitive: ends with suffix?
    template <typename U = T>
        requires std::is_same_v<U, char>
    bool ends_with_icase(const char* suffix) const;

    template <typename U = T>
        requires std::is_same_v<U, char>
    bool ends_with_icase(const ps_ptr<char>& prefix) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool equals(const ps_ptr<T>& other) const;

    bool equals(const char* other) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool equals_icase(const char* other) const;
    bool equals_icase(const ps_ptr<T>& other) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T, typename... Args>
        requires std::is_same_v<U, char>
    void assignf(const char* fmt, Args&&... args);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T, typename... Args>
        requires std::is_same_v<U, char>
    void appendf(const char* fmt, Args&&... args);

    // The parts of assignf()/appendf() that do not depend on the arguments: not inline, so ps_ptr<char> has one copy (psram_unique_ptr.cpp)
    bool placeholders_match(const char* fmt, size_t arg_count, const char* who, const char* file, int line);
    void assign_formatted(const std::string& tmp, const char* file, int line);
    void append_formatted(const std::string& tmp, const char* file, int line);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // General version: for any T (e.g. Int, Float, Structs)
    int index_of(const T& value, std::size_t start = 0) const;

    // Specialized version: only for T = char (search for individual characters)
    template <typename U = T>
        requires std::is_same_v<U, char>
    int index_of(char ch, std::size_t start = 0) const;
    // Overload for const char* (substring search)
    template <typename U = T>
        requires std::is_same_v<U, char>
    int index_of(const char* substr, std::size_t start = 0) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int32_t special_index_of(const char* needle, uint32_t needle_length, uint32_t max_length) const;
    template <typename U = T>
        requires std::is_same_v<U, char>
    int32_t special_index_of(const char* needle, uint32_t max_length) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int32_t last_special_index_of(const char* needle, uint32_t needle_length, uint32_t max_length) const;

    // Overload for C-string needle
    template <typename U = T>
        requires std::is_same_v<U, char>
    int32_t last_special_index_of(const char* needle, uint32_t max_length) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Case-insensitive substring search
    template <typename U = T>
        requires std::is_same_v<U, char>
    int index_of_icase(const char* substr, std::size_t start = 0) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    int last_index_of(char ch, int start_pos = -1) const;


    template <typename U = T>
        requires std::is_same_v<U, const char>
    int last_index_of(const char ch, int start_pos = -1) const;

    template <typename U = T>
        requires std::is_same_v<U, char>
    int last_index_of(const char* substr, int start_pos = -1) const;

    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    int index_of_substr(const char* needle, std::size_t max_pos = SIZE_MAX) const;
    ps_ptr<char> substr(size_t pos, size_t count = std::string::npos) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Specialized version: only for T = char (count occurrences of a character)
    template <typename U = T>
        requires std::is_same_v<U, char>
    int count_of(char ch, std::size_t start = 0) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    std::vector<ps_ptr<char>> split(const char* delimiters) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void toLowerCase();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void toUpperCase();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    size_t strlen() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    size_t utf8_strlen() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool is_utf8() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool isJson() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void unicodeToUTF8(const char* src);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void htmlToUTF8(const char* src);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    T* get() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    const char* c_get(const char* fallback = "") const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void print() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void println() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void set(T* ptr, std::size_t size = 0);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Special method for ps_ptr<ps_ptr<T>>
    template <typename U = T> auto at(size_t index) -> typename std::enable_if<std::is_same<U, ps_ptr<typename U::element_type>>::value, ps_ptr<typename U::element_type>&>::type;
    using element_type = T;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U> U* as() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool insert(const char* insertStr, std::size_t pos);

    bool insert(const ps_ptr<char>& insertStr, std::size_t pos);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // Only for Char: Put the buffer on the actual length +1 (for \ 0)
    template <typename U = T>
        requires std::is_same_v<U, char>
    void shrink_to_fit();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    uint64_t to_uint64(int base = 10) const;
    uint32_t to_uint32(int base = 10) const;
    uint16_t to_uint16(int base = 10) const;
    uint8_t  to_uint8(int base = 10) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int64_t to_int64(int base = 10) const;
    int32_t to_int32(int base = 10) const;
    int16_t to_int16(int base = 10) const;
    int8_t  to_int8(int base = 10) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    float to_float() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void big_endian(const uint8_t* data, uint8_t size);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void little_endian(const uint8_t* data, uint8_t size);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void remove_chars(const char* chars);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool replace(const char* from, const char* to);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T>
        requires std::is_same_v<U, char>
    void trim();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void truncate_at(char ch);

    void truncate_at(std::size_t pos);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void remove_prefix(const char* prefix);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void remove_before(char ch, bool includeChar = true);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void remove_before(int idx, bool includeIdx = true);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void shift_left(int n);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool contains(const char* substr) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool contains_with_icase(const char* substr) const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void clear();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    size_t size() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool empty() const noexcept;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool valid() const;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U> void fifo_push(const U& value);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T> U fifo_pop();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename U = T> U fifo(const T& value);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void fifo_reset();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void reset();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void hex_dump(uint16_t n = UINT16_MAX);
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    ps_ptr& operator=(const ps_ptr& other);

    ps_ptr<T>& operator=(const T* raw_ptr);

    ps_ptr<T>& operator=(T* raw_ptr);

    ps_ptr& operator=(ps_ptr&& other) noexcept;

    T* operator->() const;
    T& operator*() const;

    T& operator[](std::size_t index) noexcept;

    const T& operator[](std::size_t index) const noexcept;

    std::strong_ordering operator<=>(const ps_ptr& other) const noexcept;

    template <typename U = T>
        requires std::is_same_v<U, char>
    ps_ptr<char>& operator+=(const char* rhs);

    template <typename U = T>
        requires std::is_same_v<U, char>
    ps_ptr<char>& operator+=(const ps_ptr<char>& rhs);

    T*       begin() noexcept;
    const T* begin() const noexcept;

    T*       end() noexcept;
    const T* end() const noexcept;

    const T* cbegin() const noexcept;
    const T* cend() const noexcept;

    T*       operator+(std::size_t offset) noexcept;
    const T* operator+(std::size_t offset) const noexcept;

    void fill(const T& value);

    std::span<T> span() noexcept;

    std::span<const T> span() const noexcept;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    template <typename V> std::string to_string_any(const V& v);

    void format_append(std::string& out, const char* fmt);

    template <typename First, typename... Rest> void format_append(std::string& out, const char* fmt, First&& first, Rest&&... rest);

    struct format_spec {
        int  width = 0;
        int  precision = -1;
        char fill = ' ';
        char type = 0;
        char align = 0; // '<' left, '>' right, '^' center
        bool upper = false;
        bool align_right = false;
    };

    inline format_spec parse_format(const char* fmt);

    const char* format_next(std::string& out, const char* fmt, format_spec& fs);

    template <typename V> std::string format_value(const V& value, const format_spec& fs);

    inline size_t count_placeholders(const char* fmt);

    inline void apply_width(std::string& s, const format_spec& fs, bool numeric = false);
};
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
template <typename T>
    requires std::is_same_v<T, char>
ps_ptr<char> operator+(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
ps_ptr<char> operator+(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
ps_ptr<char> operator+(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator==(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator==(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator==(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator!=(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator!=(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator!=(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<=(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<=(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator<=(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>=(const ps_ptr<T>& lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>=(const ps_ptr<T>& lhs, const char* rhs);

template <typename T>
    requires std::is_same_v<T, char>
bool operator>=(const char* lhs, const ps_ptr<T>& rhs);

template <typename T>
    requires std::is_same_v<T, char>
std::ostream& operator<<(std::ostream& os, const ps_ptr<T>& str);

inline void free_field(char*& field) {
    if (field) {
        free(field);
        field = nullptr;
    }
}

// Variadic Auxiliary function
template <typename... Args> inline void free_fields(Args&... fields) {
    (free_field(fields), ...);
}

// Keep template definitions visible for arbitrary element types.
#include "psram_unique_ptr.cpp"

// Instantiate ps_ptr<char> once in psram_unique_ptr.cpp.
extern template class ps_ptr<char>;

#endif
