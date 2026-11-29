// Crypto backend for shared/noise.c on the Mac: CryptoKit (X25519, AES-256-GCM, SHA-256) and
// SecRandomCopyBytes, exported to C under the nc_* names declared in shared/noise.h. Nothing
// else in remmaccd is Swift. Checked by `remmaccd selftest` (RFC 7748 and the Noise vector).
import CryptoKit
import Foundation
import Security

private func bytes(_ p: UnsafePointer<UInt8>?, _ n: Int) -> Data {
    guard let p = p, n > 0 else { return Data() }
    return Data(bytes: p, count: n)
}

@_cdecl("nc_random")
public func nc_random(_ p: UnsafeMutablePointer<UInt8>?, _ n: Int) -> Bool {
    guard let p = p else { return n == 0 }
    return SecRandomCopyBytes(kSecRandomDefault, n, p) == errSecSuccess
}

@_cdecl("nc_x25519_pub")
public func nc_x25519_pub(_ priv: UnsafePointer<UInt8>?, _ pub: UnsafeMutablePointer<UInt8>?) -> Bool {
    guard let pub = pub,
          let k = try? Curve25519.KeyAgreement.PrivateKey(rawRepresentation: bytes(priv, 32)) else { return false }
    k.publicKey.rawRepresentation.copyBytes(to: pub, count: 32)
    return true
}

@_cdecl("nc_x25519")
public func nc_x25519(_ priv: UnsafePointer<UInt8>?, _ peer: UnsafePointer<UInt8>?,
                      _ out: UnsafeMutablePointer<UInt8>?) -> Bool {
    guard let out = out,
          let k = try? Curve25519.KeyAgreement.PrivateKey(rawRepresentation: bytes(priv, 32)),
          let p = try? Curve25519.KeyAgreement.PublicKey(rawRepresentation: bytes(peer, 32)),
          let s = try? k.sharedSecretFromKeyAgreement(with: p) else { return false }
    var acc: UInt8 = 0
    s.withUnsafeBytes { b in
        for i in 0..<32 {
            out[i] = b[i]
            acc |= b[i]
        }
    }
    return acc != 0      // all zero: a low-order peer key, refused
}

@_cdecl("nc_sha256")
public func nc_sha256(_ a: UnsafePointer<UInt8>?, _ alen: Int, _ b: UnsafePointer<UInt8>?, _ blen: Int,
                      _ out: UnsafeMutablePointer<UInt8>?) {
    var h = SHA256()
    if let a = a, alen > 0 { h.update(bufferPointer: UnsafeRawBufferPointer(start: a, count: alen)) }
    if let b = b, blen > 0 { h.update(bufferPointer: UnsafeRawBufferPointer(start: b, count: blen)) }
    let d = h.finalize()            // the inputs are consumed before out (which may alias them) is written
    guard let out = out else { return }
    d.withUnsafeBytes { buf in
        for i in 0..<32 { out[i] = buf[i] }
    }
}

@_cdecl("nc_aesgcm_seal")
public func nc_aesgcm_seal(_ key: UnsafePointer<UInt8>?, _ nonce: UnsafePointer<UInt8>?,
                           _ ad: UnsafePointer<UInt8>?, _ adlen: Int,
                           _ pt: UnsafePointer<UInt8>?, _ len: Int, _ ct: UnsafeMutablePointer<UInt8>?) -> Bool {
    guard let ct = ct,
          let n = try? AES.GCM.Nonce(data: bytes(nonce, 12)),
          let box = try? AES.GCM.seal(bytes(pt, len), using: SymmetricKey(data: bytes(key, 32)), nonce: n,
                                      authenticating: bytes(ad, adlen)) else { return false }
    if len > 0 { box.ciphertext.copyBytes(to: ct, count: len) }
    box.tag.copyBytes(to: ct + len, count: 16)
    return true
}

@_cdecl("nc_aesgcm_open")
public func nc_aesgcm_open(_ key: UnsafePointer<UInt8>?, _ nonce: UnsafePointer<UInt8>?,
                           _ ad: UnsafePointer<UInt8>?, _ adlen: Int,
                           _ ct: UnsafePointer<UInt8>?, _ lenWithTag: Int, _ pt: UnsafeMutablePointer<UInt8>?) -> Bool {
    guard lenWithTag >= 16, let ct = ct else { return false }
    let len = lenWithTag - 16
    guard let n = try? AES.GCM.Nonce(data: bytes(nonce, 12)),
          let box = try? AES.GCM.SealedBox(nonce: n, ciphertext: bytes(ct, len), tag: Data(bytes: ct + len, count: 16)),
          let plain = try? AES.GCM.open(box, using: SymmetricKey(data: bytes(key, 32)), authenticating: bytes(ad, adlen))
    else { return false }
    if len > 0, let pt = pt { plain.copyBytes(to: pt, count: len) }
    return true
}

@_cdecl("nc_wipe")
public func nc_wipe(_ p: UnsafeMutableRawPointer?, _ n: Int) {
    guard let p = p, n > 0 else { return }
    _ = memset_s(p, n, 0, n)
}
