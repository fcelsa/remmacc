/*
 * Secrets of remmaccd, all in the user's login keychain as generic passwords of service RD_LABEL:
 *   "server-key"      the server's X25519 static private key (32 bytes), created once;
 *   "pairing"         the pending one-time pairing secret (32 bytes) + expiry (u64 BE, Unix time);
 *   "client-<hex>"    a paired client's long-term PSK (32 bytes), keyed by its static public key.
 * Nothing is written to files. Items created by remmaccd are readable by remmaccd itself without a
 * prompt as long as its code signature stays the same (the local signing certificate).
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <time.h>
#include "remmaccd.h"

static NSString *account_for(const uint8_t pub[32])
{
    NSMutableString *s = [NSMutableString stringWithString:@"client-"];
    for (int i = 0; i < 32; i++) [s appendFormat:@"%02x", pub[i]];
    return s;
}

static NSMutableDictionary *query(NSString *account)
{
    NSMutableDictionary *q = [NSMutableDictionary dictionary];
    q[(__bridge id)kSecClass] = (__bridge id)kSecClassGenericPassword;
    q[(__bridge id)kSecAttrService] = @RD_LABEL;
    if (account) q[(__bridge id)kSecAttrAccount] = account;
    return q;
}

static NSData *kc_get_status(NSString *account, OSStatus *status)
{
    NSMutableDictionary *q = query(account);
    CFTypeRef out = NULL;
    OSStatus st;
    q[(__bridge id)kSecReturnData] = @YES;
    q[(__bridge id)kSecMatchLimit] = (__bridge id)kSecMatchLimitOne;
    st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &out);
    if (status) *status = st;
    if (st != errSecSuccess) return nil;
    return (__bridge_transfer NSData *)out;
}

static NSData *kc_get(NSString *account) { return kc_get_status(account, NULL); }

static bool kc_put(NSString *account, NSData *data)
{
    NSMutableDictionary *q = query(account);
    OSStatus st = SecItemUpdate((__bridge CFDictionaryRef)q, (__bridge CFDictionaryRef)@{ (__bridge id)kSecValueData: data });
    if (st == errSecItemNotFound) {
        q[(__bridge id)kSecValueData] = data;
        q[(__bridge id)kSecAttrLabel] = @"remmaccd";
        st = SecItemAdd((__bridge CFDictionaryRef)q, NULL);
    }
    if (st != errSecSuccess) rlog("keychain: cannot store %s (OSStatus %d)", account.UTF8String, (int)st);
    return st == errSecSuccess;
}

static void kc_del(NSString *account)
{
    SecItemDelete((__bridge CFDictionaryRef)query(account));
}

/*
 * The server's identity. A new key is made only when the keychain says there is none
 * (errSecItemNotFound), and it is only ever added, never written over: a keychain that refuses a
 * read (locked, a changed code signature, a denied prompt) must not silently turn the server into
 * another one, which every paired client would then refuse.
 */
bool store_server_key(uint8_t priv[32], bool create)
{
    @autoreleasepool {
        OSStatus st;
        NSData *d = kc_get_status(@"server-key", &st);
        NSMutableDictionary *q;
        if (d.length == 32) {
            memcpy(priv, d.bytes, 32);
            return true;
        }
        if (d || st != errSecItemNotFound) {
            rlog("server key: keychain read refused (OSStatus %d%s): no new key is made", (int)st,
                 st == errSecInteractionNotAllowed ? ", keychain locked or a prompt needed"
                 : st == errSecAuthFailed ? ", access denied (code signature changed?)" : "");
            return false;
        }
        if (!create || !nc_random(priv, 32)) return false;
        q = query(@"server-key");
        q[(__bridge id)kSecValueData] = [NSData dataWithBytes:priv length:32];
        q[(__bridge id)kSecAttrLabel] = @"remmaccd";
        st = SecItemAdd((__bridge CFDictionaryRef)q, NULL);
        if (st != errSecSuccess) {
            rlog("server key: cannot store the new key (OSStatus %d)", (int)st);
            nc_wipe(priv, 32);
            return false;
        }
        rlog("server key: created a new X25519 key in the login keychain");
        return true;
    }
}

bool store_pairing_begin(uint8_t secret[32])
{
    @autoreleasepool {
        uint8_t buf[40];
        uint64_t expiry = (uint64_t)time(NULL) + RD_PAIRING_SECONDS;
        bool ok;
        if (!nc_random(secret, 32)) return false;
        memcpy(buf, secret, 32);
        for (int i = 0; i < 8; i++) buf[32 + i] = (uint8_t)(expiry >> (56 - 8 * i));
        ok = kc_put(@"pairing", [NSData dataWithBytes:buf length:sizeof buf]);
        nc_wipe(buf, sizeof buf);
        return ok;
    }
}

bool store_pairing_get(uint8_t secret[32])
{
    @autoreleasepool {
        NSData *d = kc_get(@"pairing");
        const uint8_t *p = d.bytes;
        uint64_t expiry = 0;
        if (d.length != 40) return false;
        for (int i = 0; i < 8; i++) expiry = expiry << 8 | p[32 + i];
        if ((uint64_t)time(NULL) > expiry) {
            kc_del(@"pairing");
            return false;
        }
        memcpy(secret, p, 32);
        return true;
    }
}

void store_pairing_clear(void)
{
    @autoreleasepool { kc_del(@"pairing"); }
}

bool store_client_add(const uint8_t pub[32], const uint8_t psk[32])
{
    @autoreleasepool { return kc_put(account_for(pub), [NSData dataWithBytes:psk length:32]); }
}

static NSArray *client_accounts(void)
{
    NSMutableDictionary *q = query(nil);
    NSMutableArray *out = [NSMutableArray array];
    CFTypeRef items = NULL;
    q[(__bridge id)kSecReturnAttributes] = @YES;
    q[(__bridge id)kSecMatchLimit] = (__bridge id)kSecMatchLimitAll;
    if (SecItemCopyMatching((__bridge CFDictionaryRef)q, &items) != errSecSuccess) return out;
    for (NSDictionary *a in (__bridge_transfer NSArray *)items) {
        NSString *acc = a[(__bridge id)kSecAttrAccount];
        if ([acc hasPrefix:@"client-"]) [out addObject:acc];
    }
    return out;
}

int store_client_load(uint8_t (*pubs)[32], uint8_t (*psks)[32], int max)
{
    @autoreleasepool {
        int n = 0;
        for (NSString *acc in client_accounts()) {
            const char *hex = acc.UTF8String + 7;      /* after "client-" */
            NSData *d;
            bool ok = strlen(hex) == 64;
            if (n >= max) {
                rlog("keychain: more than %d paired clients, the rest are ignored", max);
                break;
            }
            for (int i = 0; ok && i < 32; i++) {
                unsigned v;
                ok = sscanf(hex + 2 * i, "%2x", &v) == 1;
                pubs[n][i] = (uint8_t)v;
            }
            if (!ok) continue;
            d = kc_get(acc);
            if (d.length != 32) {
                rlog("keychain: paired client %.8s... not readable (access refused?): it cannot connect", hex);
                continue;
            }
            memcpy(psks[n], d.bytes, 32);
            n++;
        }
        return n;
    }
}

int store_client_count(void)
{
    @autoreleasepool { return (int)client_accounts().count; }
}

bool store_client_name(const uint8_t pub[32], char *out, size_t cap)
{
    @autoreleasepool {
        NSMutableDictionary *q = query(account_for(pub));
        CFTypeRef a = NULL;
        NSString *s;
        q[(__bridge id)kSecReturnAttributes] = @YES;
        q[(__bridge id)kSecMatchLimit] = (__bridge id)kSecMatchLimitOne;
        if (SecItemCopyMatching((__bridge CFDictionaryRef)q, &a) != errSecSuccess) return false;
        s = ((__bridge_transfer NSDictionary *)a)[(__bridge id)kSecAttrComment];
        if (![s isKindOfClass:[NSString class]] || !s.length) return false;
        snprintf(out, cap, "%s", s.UTF8String);
        return true;
    }
}

void store_client_set_name(const uint8_t pub[32], const char *name)
{
    @autoreleasepool {
        char old[RMCP_MAX_NAME + 1];
        NSString *ns = [NSString stringWithUTF8String:name];
        OSStatus st;
        if (!ns.length || (store_client_name(pub, old, sizeof old) && !strcmp(old, name))) return;
        st = SecItemUpdate((__bridge CFDictionaryRef)query(account_for(pub)),
                           (__bridge CFDictionaryRef)@{ (__bridge id)kSecAttrComment: ns });
        if (st != errSecSuccess) rlog("keychain: cannot store the client's name (OSStatus %d)", (int)st);
    }
}

void store_client_forget(const uint8_t pub[32])
{
    @autoreleasepool { kc_del(account_for(pub)); }
}

int store_client_forget_all(void)
{
    @autoreleasepool {
        NSArray *a = client_accounts();
        for (NSString *acc in a) kc_del(acc);
        return (int)a.count;
    }
}
