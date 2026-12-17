/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_SSL && !defined TORRENT_BUILD_SIMULATOR

#include "libtorrent/aux_/system_root_certs.hpp"
#include "libtorrent/aux_/alert_manager.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/error_code.hpp"

#include <array>
#include <cstdarg>
#include <memory>

#ifdef TORRENT_USE_OPENSSL
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h> // for OPENSSL_VERSION_NUMBER
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#ifdef TORRENT_WINDOWS
#include <wincrypt.h>
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <Security/SecTrustSettings.h>
#include <Security/SecCertificate.h>
#include <Security/SecPolicy.h>
#include "libtorrent/aux_/cf_ref.hpp"
#include <openssl/err.h>
#include <openssl/x509v3.h>
#endif
#endif
#endif // TORRENT_USE_OPENSSL

#ifdef TORRENT_USE_OPENSSL
namespace {

#ifdef __clang__
#pragma clang diagnostic push
// wolfSSL's X509_get_subject_name() is a macro with a C cast
#pragma clang diagnostic ignored "-Wold-style-cast"
// OpenSSL's sk_X509_OBJECT_* functions are marked unused
#pragma clang diagnostic ignored "-Wused-but-marked-unused"
#endif
void post_ca_cert_alerts(lt::aux::alert_manager& alerts, X509_STORE* const store)
{
	if (store == nullptr)
		return;
#if !defined TORRENT_USE_WOLFSSL && OPENSSL_VERSION_NUMBER >= 0x30300000L
	auto const free_objects = [](STACK_OF(X509_OBJECT)* const objs) {
		sk_X509_OBJECT_pop_free(objs, X509_OBJECT_free);
	};
	std::unique_ptr<STACK_OF(X509_OBJECT), decltype(free_objects)> const objects_holder(
		X509_STORE_get1_objects(store), free_objects);
	STACK_OF(X509_OBJECT)* const objects = objects_holder.get();
#else
	STACK_OF(X509_OBJECT)* const objects = X509_STORE_get0_objects(store);
#endif
	if (objects == nullptr)
		return;
	for (int i = 0; i < sk_X509_OBJECT_num(objects); ++i)
	{
		// wolfSSL's sk_X509_OBJECT_value() returns void*
		X509* const cert =
			X509_OBJECT_get0_X509(static_cast<X509_OBJECT*>(sk_X509_OBJECT_value(objects, i)));
		if (cert == nullptr)
			continue;
		std::array<unsigned char, EVP_MAX_MD_SIZE> md{};
		unsigned int md_len = 0;
		if (X509_digest(cert, EVP_sha1(), md.data(), &md_len) != 1
			|| md_len != std::size_t(lt::sha1_hash::size()))
			continue;
		auto const name = X509_get_subject_name(cert);
		std::array<char, 256> subject{};
		if (X509_NAME_oneline(name, subject.data(), int(subject.size())) == nullptr)
			subject[0] = '\0';

		auto const openssl_free = [](unsigned char* const p) { OPENSSL_free(p); };
		std::unique_ptr<unsigned char, decltype(openssl_free)> common_name(nullptr, openssl_free);
		int common_name_len = 0;
		int const cn_idx = X509_NAME_get_index_by_NID(name, NID_commonName, -1);
		if (cn_idx >= 0)
		{
			unsigned char* utf8 = nullptr;
			common_name_len = ASN1_STRING_to_UTF8(
				&utf8, X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, cn_idx)));
			common_name.reset(utf8);
			if (common_name_len < 0)
				common_name_len = 0;
		}

		alerts.emplace_alert<lt::ca_cert_alert>(
			lt::sha1_hash(reinterpret_cast<char const*>(md.data())),
			lt::string_view(subject.data()),
			lt::string_view(
				reinterpret_cast<char const*>(common_name.get()), std::size_t(common_name_len)));
	}
}
#ifdef __clang__
#pragma clang diagnostic pop
#endif
}
#endif

#if defined TORRENT_USE_OPENSSL && defined __APPLE__ && TARGET_OS_OSX
namespace {

enum class trust_result
{
	trusted,
	denied,
	unspecified
};

// evaluate a certificate's admin/user trust settings for the SSL policy,
// modeling certificate-transparency-go's x509/root_cgo_darwin.go
trust_result ssl_trust_result(SecCertificateRef cert)
{
	lt::aux::CFRef<CFArrayRef> settings;
	// user trust settings overrule admin trust settings
	for (auto const domain : {kSecTrustSettingsDomainUser, kSecTrustSettingsDomainAdmin})
	{
		CFArrayRef settings_ptr = nullptr;
		OSStatus const status = SecTrustSettingsCopyTrustSettings(cert, domain, &settings_ptr);
		// the array may be returned even on failure
		settings = lt::aux::CFRef<CFArrayRef>{settings_ptr};
		if (status == errSecSuccess && settings)
			break;
		settings = nullptr;
	}
	if (!settings)
		return trust_result::unspecified;

	// an empty settings array means "always trust this certificate"
	if (CFArrayGetCount(settings.get()) == 0)
		return trust_result::trusted;

	trust_result result = trust_result::unspecified;
	CFIndex const num_settings = CFArrayGetCount(settings.get());
	for (CFIndex i = 0; i < num_settings; ++i)
	{
		CFTypeRef const entry = CFArrayGetValueAtIndex(settings.get(), i);
		if (entry == nullptr || CFGetTypeID(entry) != CFDictionaryGetTypeID())
			continue;
		auto const dict = static_cast<CFDictionaryRef>(entry);
		// skip settings constrained to a non-SSL policy
		CFTypeRef policy_value = nullptr;
		if (CFDictionaryGetValueIfPresent(dict, kSecTrustSettingsPolicy, &policy_value)
			&& policy_value != nullptr)
		{
			if (CFGetTypeID(policy_value) != SecPolicyGetTypeID())
				continue;
			auto const policy = static_cast<SecPolicyRef>(const_cast<void*>(policy_value));
			lt::aux::CFRef<CFDictionaryRef> const props{SecPolicyCopyProperties(policy)};
			CFTypeRef const oid =
				props ? CFDictionaryGetValue(props.get(), kSecPolicyOid) : nullptr;
			if (oid == nullptr || !CFEqual(oid, kSecPolicyAppleSSL))
				continue;
		}
		// skip settings restricted to a hostname
		if (CFDictionaryContainsKey(dict, kSecTrustSettingsPolicyString))
			continue;

		// a missing result key defaults to TrustRoot; a malformed entry
		// is skipped rather than trusted
		int value = kSecTrustSettingsResultTrustRoot;
		CFTypeRef const value_ref = CFDictionaryGetValue(dict, kSecTrustSettingsResult);
		if (value_ref != nullptr)
		{
			if (CFGetTypeID(value_ref) != CFNumberGetTypeID()
				|| !CFNumberGetValue(static_cast<CFNumberRef>(value_ref), kCFNumberIntType, &value))
				continue;
		}
		if (value == kSecTrustSettingsResultTrustRoot
			|| value == kSecTrustSettingsResultTrustAsRoot)
		{
			result = trust_result::trusted;
			break;
		}
		if (value == kSecTrustSettingsResultDeny)
		{
			result = trust_result::denied;
			break;
		}
		// Unspecified or Invalid: keep looking
	}
	return result;
}
}
#endif // TORRENT_USE_OPENSSL && __APPLE__ && TARGET_OS_OSX

namespace libtorrent::aux {

namespace {
#ifndef TORRENT_DISABLE_LOGGING
void log(alert_manager& alerts, char const* fmt, ...) TORRENT_FORMAT(2, 3);

void log(alert_manager& alerts, char const* fmt, ...)
{
	if (!alerts.should_post<log_alert>())
		return;
	va_list v;
	va_start(v, fmt);
	alerts.emplace_alert<log_alert>(fmt, v);
	va_end(v);
}
#endif
}

void load_system_root_certs(ssl::context& ssl_context, alert_manager& alerts)
{
	TORRENT_UNUSED(alerts);
	error_code ec;
	// on macOS, these paths may re-add roots that were distrusted in the
	// system trust settings. Kept for SSL_CERT_FILE/SSL_CERT_DIR support
	ssl_context.set_default_verify_paths(ec);
#ifndef TORRENT_DISABLE_LOGGING
	if (ec)
		log(alerts, "SSL set_default verify_paths failed: %s", ec.message().c_str());
	ec.clear();
#endif
#if defined TORRENT_WINDOWS && defined TORRENT_USE_OPENSSL && !defined TORRENT_WINRT
	// TODO: come up with some abstraction to do this for gnutls as well
	// load certificates from the windows system certificate store
	X509_STORE* const store = X509_STORE_new();
	if (store)
	{
		HCERTSTORE const system_store = CertOpenSystemStoreA(0, "ROOT");
		// this is best effort
		if (system_store)
		{
			CERT_CONTEXT const* ctx = nullptr;
			while ((ctx = CertEnumCertificatesInStore(system_store, ctx)) != nullptr)
			{
				unsigned char const* cert_ptr =
					reinterpret_cast<unsigned char const*>(ctx->pbCertEncoded);
				X509* const x509 = d2i_X509(nullptr, &cert_ptr, ctx->cbCertEncoded);
				// this is best effort
				if (!x509)
					continue;
				X509_STORE_add_cert(store, x509);
				X509_free(x509);
			}
			CertFreeCertificateContext(ctx);
			CertCloseStore(system_store, 0);
		}
	}

	SSL_CTX* const ssl_ctx = ssl_context.native_handle();
	SSL_CTX_set_cert_store(ssl_ctx, store);
#endif
#ifdef __APPLE__
	bool load_cert_bundle = true;
#if defined TORRENT_USE_OPENSSL && TARGET_OS_OSX
	// load certificates from the macOS system trust settings, mirroring
	// the Windows system certificate store loading above. /etc/ssl/cert.pem
	// is a static subset of the system roots and may lack recently added CAs
	{
		X509_STORE* const store = SSL_CTX_get_cert_store(ssl_context.native_handle());
		for (auto const domain : {kSecTrustSettingsDomainSystem,
				 kSecTrustSettingsDomainAdmin,
				 kSecTrustSettingsDomainUser})
		{
			CFArrayRef certs_ptr = nullptr;
			OSStatus const status = SecTrustSettingsCopyCertificates(domain, &certs_ptr);
			// the array may be returned even on failure
			aux::CFRef<CFArrayRef> const certs{certs_ptr};
			// this is best effort
			if (status != errSecSuccess || !certs)
				continue;
			CFIndex const num_certs = CFArrayGetCount(certs.get());
			// /etc/ssl/cert.pem is a stale copy of the system roots, and would
			// re-add ones distrusted in the admin or user trust settings
			if (domain == kSecTrustSettingsDomainSystem && num_certs > 0)
				load_cert_bundle = false;
			for (CFIndex i = 0; i < num_certs; ++i)
			{
				auto const cert = static_cast<SecCertificateRef>(
					const_cast<void*>(CFArrayGetValueAtIndex(certs.get(), i)));
				if (cert == nullptr)
					continue;

				// system anchors are trusted unless overruled by admin/user
				// settings; other domains require a positive trust decision
				trust_result const trust = ssl_trust_result(cert);
				bool const trusted = domain == kSecTrustSettingsDomainSystem
					? trust != trust_result::denied
					: trust == trust_result::trusted;
				if (!trusted)
					continue;

				aux::CFRef<CFDataRef> const der{SecCertificateCopyData(cert)};
				if (!der)
					continue;
				unsigned char const* cert_ptr = CFDataGetBytePtr(der.get());
#ifdef TORRENT_USE_WOLFSSL
				using der_len_t = int;
#else
				using der_len_t = long;
#endif
				std::unique_ptr<X509, decltype(&X509_free)> const x509(
					d2i_X509(
						nullptr, &cert_ptr, static_cast<der_len_t>(CFDataGetLength(der.get()))),
					&X509_free);
				// this is best effort
				if (!x509)
					continue;
					// OpenSSL only accepts self-signed certificates as roots, since we
					// don't set X509_V_FLAG_PARTIAL_CHAIN
#ifdef TORRENT_USE_WOLFSSL
				// wolfSSL has no EXFLAG_SS, this compares the names and key ids
				// the same way
				if (X509_check_issued(x509.get(), x509.get()) != X509_V_OK)
					continue;
#else
				if (!(X509_get_extension_flags(x509.get()) & EXFLAG_SS))
					continue;
#endif
				X509_STORE_add_cert(store, x509.get());
			}
		}
		// the same certificate may appear in more than one domain; don't
		// leave stale errors in the OpenSSL error queue
		ERR_clear_error();
	}
#endif // TORRENT_USE_OPENSSL && TARGET_OS_OSX
	if (load_cert_bundle)
	{
		ssl_context.load_verify_file("/etc/ssl/cert.pem", ec);
#ifndef TORRENT_DISABLE_LOGGING
		if (ec)
			log(alerts, "SSL load_verify_file failed: %s", ec.message().c_str());
#endif
		ec.clear();
		ssl_context.add_verify_path("/etc/ssl/certs", ec);
#ifndef TORRENT_DISABLE_LOGGING
		if (ec)
			log(alerts, "SSL add_verify_path failed: %s", ec.message().c_str());
#endif
		ec.clear();
	}
#endif // __APPLE__
#ifdef __linux__
	// Debian, Ubuntu, Alpine, openSUSE
	ssl_context.load_verify_file("/etc/ssl/certs/ca-certificates.crt", ec);
#ifndef TORRENT_DISABLE_LOGGING
	if (ec)
		log(alerts, "SSL load_verify_file failed: %s", ec.message().c_str());
#endif
	ec.clear();
	// RHEL, Fedora, CentOS
	ssl_context.load_verify_file("/etc/pki/tls/certs/ca-bundle.crt", ec);
#ifndef TORRENT_DISABLE_LOGGING
	if (ec)
		log(alerts, "SSL load_verify_file failed: %s", ec.message().c_str());
#endif
	ec.clear();
#endif // __linux__
#ifdef TORRENT_USE_OPENSSL
	// OpenSSL loads certificates in hashed directories on demand, during
	// verification, so those aren't in the store yet
	if (alerts.should_post<ca_cert_alert>())
		post_ca_cert_alerts(alerts, SSL_CTX_get_cert_store(ssl_context.native_handle()));
#endif
}
}

#endif // TORRENT_USE_SSL && !TORRENT_BUILD_SIMULATOR
