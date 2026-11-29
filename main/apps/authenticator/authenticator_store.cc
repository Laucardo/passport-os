#include "authenticator_store.h"
#include "authenticator_core.h"
#include "apps/reminders/reminder_core.h"

#include "esp_random.h"
extern "C" {
#include "mbedtls/constant_time.h"
}
#include "mbedtls/gcm.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {
constexpr char kAccounts[] = "passport_2fa";
constexpr char kKeyspace[] = "passport_2fakey";
std::mutex store_mutex;

// Keep the identity partition untouched. On stock hardware a raw NVS backup
// contains both namespaces and must be protected like the original seeds.
using Key = uint8_t[32];
struct Account {
    char name[kAuthenticatorNameBytes + 1];
    uint8_t length;
    uint8_t seed[authenticator::kMaxSeedBytes];
};
struct Sealed {
    uint8_t version;
    uint8_t nonce[12];
    uint8_t tag[16];
    uint8_t ciphertext[sizeof(Account)];
};
static_assert(sizeof(Account) == 114 && sizeof(Sealed) == 143);

template<class T> struct Sensitive {
    T value{};
    ~Sensitive() { mbedtls_platform_zeroize(&value, sizeof(value)); }
};
struct Handle {
    nvs_handle_t value = 0;
    ~Handle() { if (value) nvs_close(value); }
};
struct Gcm {
    mbedtls_gcm_context ctx;
    Gcm() { mbedtls_gcm_init(&ctx); }
    ~Gcm() { mbedtls_gcm_free(&ctx); }
};

bool valid_name(const char *name) {
    return name && strnlen(name, kAuthenticatorNameBytes + 1) <= kAuthenticatorNameBytes &&
           reminders::valid_title(name);
}

void slot_key(size_t index, char (&label)[8]) {
    std::snprintf(label, sizeof(label), "acc%u", static_cast<unsigned>(index));
}

esp_err_t read_exact(nvs_handle_t handle, const char *label, void *dest, size_t expected) {
    size_t size = expected;
    esp_err_t err = nvs_get_blob(handle, label, dest, &size);
    return err == ESP_OK && size != expected ? ESP_ERR_INVALID_SIZE : err;
}

// Each account is a single atomic NVS value. Derive the count from slots so a
// power cut cannot leave a new account out of sync with a separate index.
bool count_slots(nvs_handle_t handle, size_t &count) {
    count = 0;
    for (size_t i = 0; i < kAuthenticatorCapacity; ++i) {
        char label[8];
        slot_key(i, label);
        size_t bytes = 0;
        const esp_err_t err = nvs_get_blob(handle, label, nullptr, &bytes);
        if (err == ESP_ERR_NVS_NOT_FOUND) continue;
        if (err != ESP_OK || bytes != sizeof(Sealed) || i != count) return false;
        ++count;
    }
    return true;
}

bool load_key(bool may_create, Key &key) {
    Handle handle;
    if (nvs_open(kKeyspace, may_create ? NVS_READWRITE : NVS_READONLY, &handle.value) != ESP_OK) return false;
    const esp_err_t err = read_exact(handle.value, "aes256", key, sizeof(key));
    if (err == ESP_OK) return true;
    if (!may_create || err != ESP_ERR_NVS_NOT_FOUND) return false;
    // Import runs while Wi-Fi is active (hardware entropy source enabled).
    // Commit the wrapping key before writing the first account.
    esp_fill_random(key, sizeof(key));
    return nvs_set_blob(handle.value, "aes256", key, sizeof(key)) == ESP_OK &&
           nvs_commit(handle.value) == ESP_OK;
}

bool open_record(nvs_handle_t handle, size_t index, const Key &key, Account &account) {
    char label[8];
    slot_key(index, label);
    Sealed sealed{};
    if (read_exact(handle, label, &sealed, sizeof(sealed)) != ESP_OK || sealed.version != 1) return false;
    const uint8_t aad[] = {sealed.version, static_cast<uint8_t>(index)};
    Gcm gcm;
    if (mbedtls_gcm_setkey(&gcm.ctx, MBEDTLS_CIPHER_ID_AES, key, 256) != 0 ||
        mbedtls_gcm_auth_decrypt(&gcm.ctx, sizeof(account), sealed.nonce, sizeof(sealed.nonce),
                                 aad, sizeof(aad), sealed.tag, sizeof(sealed.tag),
                                 sealed.ciphertext, reinterpret_cast<uint8_t *>(&account)) != 0) return false;
    return valid_name(account.name) && account.length > 0 && account.length <= sizeof(account.seed);
}

bool store_record(nvs_handle_t handle, size_t index, const Key &key, const Account &account) {
    Sealed sealed{};
    sealed.version = 1;
    esp_fill_random(sealed.nonce, sizeof(sealed.nonce));
    const uint8_t aad[] = {sealed.version, static_cast<uint8_t>(index)};
    Gcm gcm;
    if (mbedtls_gcm_setkey(&gcm.ctx, MBEDTLS_CIPHER_ID_AES, key, 256) != 0 ||
        mbedtls_gcm_crypt_and_tag(&gcm.ctx, MBEDTLS_GCM_ENCRYPT, sizeof(account),
                                  sealed.nonce, sizeof(sealed.nonce), aad, sizeof(aad),
                                  reinterpret_cast<const uint8_t *>(&account), sealed.ciphertext,
                                  sizeof(sealed.tag), sealed.tag) != 0) return false;
    char label[8];
    slot_key(index, label);
    return nvs_set_blob(handle, label, &sealed, sizeof(sealed)) == ESP_OK && nvs_commit(handle) == ESP_OK;
}

bool read_account(size_t index, Account &account) {
    if (index >= kAuthenticatorCapacity) return false;
    Handle handle;
    Sensitive<Key> key;
    return nvs_open(kAccounts, NVS_READONLY, &handle.value) == ESP_OK &&
           load_key(false, key.value) && open_record(handle.value, index, key.value, account);
}
}

AuthenticatorSave authenticator_save(const char *name, const char *secret) {
    if (!valid_name(name)) return AuthenticatorSave::InvalidName;
    Sensitive<Account> input;
    if (!authenticator::decode_seed(secret, input.value.seed, input.value.length))
        return AuthenticatorSave::InvalidSecret;
    std::strcpy(input.value.name, name);
    std::lock_guard<std::mutex> lock(store_mutex);
    Handle handle;
    size_t count = 0;
    Sensitive<Key> key;
    if (nvs_open(kAccounts, NVS_READWRITE, &handle.value) != ESP_OK ||
        !count_slots(handle.value, count) || !load_key(count == 0, key.value))
        return AuthenticatorSave::StorageError;
    for (size_t i = 0; i < count; ++i) {
        Sensitive<Account> stored;
        if (!open_record(handle.value, i, key.value, stored.value)) return AuthenticatorSave::StorageError;
        if (std::strcmp(stored.value.name, name) == 0) {
            const bool same = stored.value.length == input.value.length &&
                mbedtls_ct_memcmp(stored.value.seed, input.value.seed, input.value.length) == 0;
            return same ? AuthenticatorSave::Ok : AuthenticatorSave::DuplicateName;
        }
    }
    if (count == kAuthenticatorCapacity) return AuthenticatorSave::Full;
    return store_record(handle.value, count, key.value, input.value) ?
           AuthenticatorSave::Ok : AuthenticatorSave::StorageError;
}

bool authenticator_count(size_t &count) {
    std::lock_guard<std::mutex> lock(store_mutex);
    Handle handle;
    count = 0;
    const esp_err_t err = nvs_open(kAccounts, NVS_READONLY, &handle.value);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    size_t slots = 0;
    if (err != ESP_OK || !count_slots(handle.value, slots)) return false;
    count = slots;
    return true;
}

bool authenticator_name(size_t index, char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lock(store_mutex);
    Sensitive<Account> account;
    if (!read_account(index, account.value) || std::strlen(account.value.name) >= size) return false;
    std::strcpy(out, account.value.name);
    return true;
}

bool authenticator_code(size_t index, uint64_t epoch, char out[7]) {
    if (!out) return false;
    out[0] = '\0';
    std::lock_guard<std::mutex> lock(store_mutex);
    Sensitive<Account> account;
    return read_account(index, account.value) &&
           authenticator::totp(account.value.seed, account.value.length, epoch, out);
}
