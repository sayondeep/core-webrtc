// psa_init.h — switch the crypto library on (Step 19).
//
// From here on the stack uses Mbed TLS for what it would be unwise to write by
// hand: SHA-256, AES, elliptic curves, certificates, the DTLS handshake.
// Mbed TLS 4 offers its algorithms through the PSA Crypto API ("Platform
// Security Architecture", a standard C API from Arm):
//
//   psa_crypto_init()        once, before anything else: sets up the random
//                            generator (on the ESP32 from the hardware RNG)
//   psa_hash_compute()       SHA-256                            -> sha256.h
//   psa_generate_key()       make a key INSIDE the library; you get a number
//                            (a key id) back, never the private key itself
//   psa_sign_hash() ...      use a key by its id
//
// "By id" is the point of PSA: the private key can live where our code cannot
// read it — in the library's memory here, in a secure element or the chip's
// key storage on a device.

#pragma once

namespace wr {

// Safe to call any number of times. False: the library could not start (no
// entropy source, out of memory) — nothing that needs crypto will work.
bool crypto_init();

}  // namespace wr
