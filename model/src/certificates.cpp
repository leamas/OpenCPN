/***************************************************************************
 *   Copyright (C) 2022 by David S. Register                               *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, see <https://www.gnu.org/licenses/>. *
 **************************************************************************/

/**
 * \file
 *
 * Implement certificates.h  -- TLS Certificate support
 */

#include "config.h"

#include <iostream>
#include <cstdio>
// #include <cstdio>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef __MSVC__
#include "openssl/applink.c"
#endif

#ifdef HAVE_OCPN_LOG
#include "model/logger.h"
#define cerr ERROR_LOG
#endif

using namespace std;
static bool add_extension(X509 *cert, int nid, const char *value) {
  X509V3_CTX ctx;

  X509V3_set_ctx_nodb(&ctx);

  // Self-signed certificate: issuer and subject are the same.
  X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);

  X509_EXTENSION *ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);

  if (!ext) {
    ERR_print_errors_fp(stderr);
    return false;
  }

  int result = X509_add_ext(cert, ext, -1);

  X509_EXTENSION_free(ext);

  if (result != 1) {
    ERR_print_errors_fp(stderr);
    return false;
  }

  return true;
}

EVP_PKEY *generate_key() {
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
  if (!ctx) {
    ERR_print_errors_fp(stderr);
    return nullptr;
  }

  EVP_PKEY *pkey = nullptr;

  bool ok = EVP_PKEY_keygen_init(ctx) > 0 &&
            EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) > 0 &&
            EVP_PKEY_keygen(ctx, &pkey) > 0;

  EVP_PKEY_CTX_free(ctx);

  if (!ok) {
    ERR_print_errors_fp(stderr);
    EVP_PKEY_free(pkey);
    return nullptr;
  }

  return pkey;
}

X509 *generate_x509(EVP_PKEY *pkey, const std::string &ipv4) {
  X509 *cert = X509_new();

  if (!cert) {
    ERR_print_errors_fp(stderr);
    return nullptr;
  }

  auto fail = [&]() -> X509 * {
    ERR_print_errors_fp(stderr);
    X509_free(cert);
    return nullptr;
  };

  // X.509 version 3
  if (X509_set_version(cert, 2) != 1) return fail();

  // Serial number
  if (ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) != 1) return fail();

  // Validity
  if (!X509_gmtime_adj(X509_get_notBefore(cert), 0)) return fail();

  if (!X509_gmtime_adj(X509_get_notAfter(cert), 31536000L)) return fail();

  // Public key
  if (X509_set_pubkey(cert, pkey) != 1) return fail();

  // Subject
  X509_NAME *subject = X509_get_subject_name(cert);

  if (!subject) return fail();

  if (X509_NAME_add_entry_by_txt(subject, "C", MBSTRING_ASC,
                                 (const unsigned char *)"CA", -1, -1, 0) != 1)
    return fail();

  if (X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_ASC,
                                 (const unsigned char *)"MyCompany", -1, -1,
                                 0) != 1)
    return fail();

  if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                 (const unsigned char *)"localhost", -1, -1,
                                 0) != 1)
    return fail();

  // Self-signed certificate
  if (X509_set_issuer_name(cert, subject) != 1) return fail();

  // Basic constraints
  if (!add_extension(cert, NID_basic_constraints, "critical,CA:FALSE"))
    return fail();

  // Key usage
  if (!add_extension(cert, NID_key_usage,
                     "critical,digitalSignature,keyEncipherment"))
    return fail();

  // Extended key usage
  if (!add_extension(cert, NID_ext_key_usage, "serverAuth")) return fail();

  // Subject Alternative Name
  std::string san = "IP:" + ipv4 + ",DNS:localhost";

  if (!add_extension(cert, NID_subject_alt_name, san.c_str())) return fail();

  // Subject key identifier
  if (!add_extension(cert, NID_subject_key_identifier, "hash")) return fail();

  // Sign with SHA-256
  if (!X509_sign(cert, pkey, EVP_sha256())) return fail();

  return cert;
}

bool write_to_disk(EVP_PKEY *pkey, X509 *cert, std::string cert_directory) {
  if (!cert_directory.empty() && cert_directory.back() != '/' &&
      cert_directory.back() != '\\')
    cert_directory += '/';

  // Write private key.
  std::string key_file = cert_directory + "key.pem";

  FILE *fp = fopen(key_file.c_str(), "wb");
  if (!fp) {
    perror("Opening key.pem");
    return false;
  }

  bool ok =
      PEM_write_PrivateKey(fp, pkey, nullptr, nullptr, 0, nullptr, nullptr);

  fclose(fp);

  if (!ok) {
    ERR_print_errors_fp(stderr);
    return false;
  }

  // Write certificate.
  std::string cert_file = cert_directory + "cert.pem";

  fp = fopen(cert_file.c_str(), "wb");
  if (!fp) {
    perror("Opening cert.pem");
    return false;
  }

  ok = PEM_write_X509(fp, cert);

  fclose(fp);

  if (!ok) {
    ERR_print_errors_fp(stderr);
    return false;
  }

  return true;
}

int make_certificate(const string &ipv4, string destination_dir) {
  /* Generate the key. */
  if (getenv("OCPN_DEBUG_CERT")) cout << "Generating RSA key..." << endl;

  EVP_PKEY *pkey = generate_key();
  if (!pkey) return 1;

  /* Generate the certificate. */
  if (getenv("OCPN_DEBUG_CERT"))
    cout << "Generating x509 certificate..." << endl;

  X509 *x509 = generate_x509(pkey, ipv4);
  if (!x509) {
    EVP_PKEY_free(pkey);
    return 1;
  }

  /* Write the private key and certificate out to disk. */
  if (getenv("OCPN_DEBUG_CERT"))
    cout << "Writing key and certificate to disk..." << endl;

  bool ret = write_to_disk(pkey, x509, std::move(destination_dir));
  EVP_PKEY_free(pkey);
  X509_free(x509);

  if (ret) {
    if (getenv("OCPN_DEBUG_CERT")) cout << "Success!" << endl;
    return 0;
  } else
    return 1;
}
