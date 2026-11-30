/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyInfo;
import android.security.keystore.KeyProperties;
import android.security.keystore.KeyProtection;

import com.gesher.app.AndroidKeyStoreSecretKeys.Authorization;

import java.io.IOException;
import java.io.NotSerializableException;
import java.io.ObjectOutputStream;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.AlgorithmParameters;
import java.security.InvalidAlgorithmParameterException;
import java.security.InvalidKeyException;
import java.security.InvalidParameterException;
import java.security.Key;
import java.security.KeyFactory;
import java.security.KeyFactorySpi;
import java.security.NoSuchAlgorithmException;
import java.security.PrivateKey;
import java.security.Provider;
import java.security.PublicKey;
import java.security.SecureRandom;
import java.security.Security;
import java.security.Signature;
import java.security.SignatureException;
import java.security.SignatureSpi;
import java.security.interfaces.ECKey;
import java.security.interfaces.ECPublicKey;
import java.security.interfaces.RSAKey;
import java.security.interfaces.RSAPublicKey;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.ECParameterSpec;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.KeySpec;
import java.util.Date;
import java.util.UUID;

import javax.crypto.BadPaddingException;
import javax.crypto.Cipher;
import javax.crypto.CipherSpi;
import javax.crypto.IllegalBlockSizeException;
import javax.crypto.KeyAgreement;
import javax.crypto.KeyAgreementSpi;
import javax.crypto.NoSuchPaddingException;
import javax.crypto.SecretKey;
import javax.crypto.ShortBufferException;
import javax.crypto.spec.OAEPParameterSpec;

import static android.security.keystore.KeyProperties.*;

/**
 * AndroidKeyStore RSA and EC private keys. Apps get opaque handles, as Android's
 * AndroidKeyStoreRSAPrivateKey and AndroidKeyStoreECPrivateKey: no encoding, no key
 * material. Every Signature, Cipher and KeyAgreement initialization checks the key's
 * stored authorization (purpose, digest, padding, validity) and only then runs the
 * operation in a platform provider. Public-key operations are ordinary software
 * operations, as on Android.
 */
final class AndroidKeyStorePrivateKeys {
    private AndroidKeyStorePrivateKeys() {}

    private static final String[] ALL_DIGESTS = {
        DIGEST_NONE, DIGEST_MD5, DIGEST_SHA1, DIGEST_SHA224, DIGEST_SHA256, DIGEST_SHA384, DIGEST_SHA512
    };

    // --- authorizations --------------------------------------------------------------

    static int bits(Key key) throws InvalidKeyException {
        if (key instanceof RSAKey rsa) return rsa.getModulus().bitLength();
        if (key instanceof ECKey ec) return ec.getParams().getCurve().getField().getFieldSize();
        throw new InvalidKeyException("Unsupported AndroidKeyStore key " + key.getAlgorithm());
    }

    /** A KeyGenParameterSpec's authorization for a new RSA or EC key pair. */
    static Authorization generated(String algorithm, KeyGenParameterSpec spec)
            throws InvalidAlgorithmParameterException {
        return mgf1(spec.isMgf1DigestsSpecified() ? spec.getMgf1Digests() : null, pair(algorithm, ORIGIN_GENERATED, spec.getPurposes(), spec.getBlockModes(),
                spec.getEncryptionPaddings(), spec.getSignaturePaddings(),
                spec.isDigestsSpecified() ? spec.getDigests() : null,
                spec.isRandomizedEncryptionRequired(), spec.getKeyValidityStart(),
                spec.getKeyValidityForOriginationEnd(), spec.getKeyValidityForConsumptionEnd()))
                .withUses(spec.getMaxUsageCount());
    }

    private static Authorization mgf1(java.util.Set<String> digests, Authorization authorization)
            throws InvalidAlgorithmParameterException {
        if (digests == null || digests.isEmpty()) return authorization;
        String[] names = digests.toArray(new String[0]);
        try {
            KeyProperties.Digest.allToKeymaster(names);
        } catch (IllegalArgumentException e) {
            throw new InvalidAlgorithmParameterException(e);
        }
        return authorization.withMgf1Digests(AndroidKeyStoreSecretKeys.canonical(names,
                KeyProperties.Digest::toKeymaster, KeyProperties.Digest::fromKeymaster));
    }

    /** A KeyProtection's authorization for an imported RSA or EC private key. */
    static Authorization imported(String algorithm, KeyProtection spec)
            throws InvalidAlgorithmParameterException {
        AndroidKeyStoreSecretKeys.validateImportProtection(spec);
        return mgf1(spec.isMgf1DigestsSpecified() ? spec.getMgf1Digests() : null,
                pair(algorithm, ORIGIN_IMPORTED, spec.getPurposes(), spec.getBlockModes(),
                spec.getEncryptionPaddings(), spec.getSignaturePaddings(),
                spec.isDigestsSpecified() ? spec.getDigests() : null,
                spec.isRandomizedEncryptionRequired(), spec.getKeyValidityStart(),
                spec.getKeyValidityForOriginationEnd(), spec.getKeyValidityForConsumptionEnd()))
                .withUses(spec.getMaxUsageCount());
    }

    /**
     * Android's legacy authorization (KeyPairGeneratorSpec, or KeyStore.setKeyEntry without
     * KeyProtection): every purpose, digest and padding the algorithm supports, without
     * randomized encryption. The key itself still never leaves the keystore.
     */
    static Authorization unrestricted(String algorithm, int bits, int origin, UUID id) {
        boolean rsa = KEY_ALGORITHM_RSA.equalsIgnoreCase(algorithm);
        int purposes = rsa ? PURPOSE_ENCRYPT | PURPOSE_DECRYPT | PURPOSE_SIGN | PURPOSE_VERIFY
                : PURPOSE_SIGN | PURPOSE_VERIFY;  // Android's legacy EC keys predate key agreement
        String[] encryption = rsa ? new String[] {ENCRYPTION_PADDING_NONE, ENCRYPTION_PADDING_RSA_PKCS1,
                ENCRYPTION_PADDING_RSA_OAEP} : new String[0];
        String[] signature = rsa ? new String[] {SIGNATURE_PADDING_RSA_PKCS1, SIGNATURE_PADDING_RSA_PSS}
                : new String[0];
        String[] modes = rsa ? new String[] {BLOCK_MODE_ECB} : new String[0];
        return new Authorization(id, bits, origin, purposes, modes, encryption, signature,
                ALL_DIGESTS.clone(), false, null, null, null);
    }

    /** A legacy entry's stable identity: the same alias and creation give the same handle. */
    static UUID legacyId(String alias, Date created) {
        return UUID.nameUUIDFromBytes((alias + '\0' + created.getTime()).getBytes(StandardCharsets.UTF_8));
    }

    private static Authorization pair(String algorithm, int origin, int purposes, String[] modes,
            String[] encryptionPaddings, String[] signaturePaddings, String[] digests,
            boolean randomized, Date start, Date originationEnd, Date consumptionEnd)
            throws InvalidAlgorithmParameterException {
        boolean rsa = KEY_ALGORITHM_RSA.equalsIgnoreCase(algorithm);
        try {
            KeyProperties.Purpose.allToKeymaster(purposes);
            KeyProperties.BlockMode.allToKeymaster(modes);
            KeyProperties.EncryptionPadding.allToKeymaster(encryptionPaddings);
            KeyProperties.SignaturePadding.allToKeymaster(signaturePaddings);
            if (digests != null) KeyProperties.Digest.allToKeymaster(digests);
        } catch (IllegalArgumentException e) {
            throw new InvalidAlgorithmParameterException(e);
        }
        if (!rsa) {
            if ((purposes & (PURPOSE_ENCRYPT | PURPOSE_DECRYPT | PURPOSE_WRAP_KEY)) != 0) {
                throw new InvalidAlgorithmParameterException("EC keys do not support encryption");
            }
            if (encryptionPaddings.length != 0 || signaturePaddings.length != 0 || modes.length != 0) {
                throw new InvalidAlgorithmParameterException(
                        "EC keys do not use block modes, encryption paddings or signature paddings");
            }
        } else if ((purposes & PURPOSE_ENCRYPT) != 0 && randomized
                && AndroidKeyStoreSecretKeys.contains(encryptionPaddings, ENCRYPTION_PADDING_NONE)) {
            throw new InvalidAlgorithmParameterException("Randomized encryption (IND-CPA) required but"
                    + " may be violated by padding scheme: " + ENCRYPTION_PADDING_NONE);
        }
        return new Authorization(null, 0, origin, purposes,
                AndroidKeyStoreSecretKeys.canonical(modes, KeyProperties.BlockMode::toKeymaster,
                        KeyProperties.BlockMode::fromKeymaster),
                AndroidKeyStoreSecretKeys.canonical(encryptionPaddings,
                        KeyProperties.EncryptionPadding::toKeymaster,
                        KeyProperties.EncryptionPadding::fromKeymaster),
                AndroidKeyStoreSecretKeys.canonical(signaturePaddings,
                        KeyProperties.SignaturePadding::toKeymaster,
                        KeyProperties.SignaturePadding::fromKeymaster),
                digests == null ? new String[0] : AndroidKeyStoreSecretKeys.canonical(digests,
                        KeyProperties.Digest::toKeymaster, KeyProperties.Digest::fromKeymaster),
                randomized, start, originationEnd, consumptionEnd);
    }

    // --- the handles -----------------------------------------------------------------

    /** An AndroidKeyStore private key: an alias and generation, never the key material. */
    abstract static class Handle implements PrivateKey {
        private static final long serialVersionUID = 1L;
        final String alias;
        final UUID id;
        final PublicKey publicKey;

        Handle(String alias, UUID id, PublicKey publicKey) {
            this.alias = alias;
            this.id = id;
            this.publicKey = publicKey;
        }

        @Override public String getAlgorithm() { return publicKey.getAlgorithm(); }
        @Override public String getFormat() { return null; }
        @Override public byte[] getEncoded() { return null; }

        private void writeObject(ObjectOutputStream out) throws IOException {
            throw new NotSerializableException("AndroidKeyStore key");
        }
    }

    static final class RsaHandle extends Handle implements RSAKey {
        private static final long serialVersionUID = 1L;
        RsaHandle(String alias, UUID id, RSAPublicKey publicKey) { super(alias, id, publicKey); }
        @Override public BigInteger getModulus() { return ((RSAPublicKey) publicKey).getModulus(); }
    }

    static final class EcHandle extends Handle implements ECKey {
        private static final long serialVersionUID = 1L;
        EcHandle(String alias, UUID id, ECPublicKey publicKey) { super(alias, id, publicKey); }
        @Override public ECParameterSpec getParams() { return ((ECPublicKey) publicKey).getParams(); }
    }

    static PrivateKey handle(String alias, UUID id, PublicKey publicKey) {
        if (publicKey instanceof RSAPublicKey rsa) return new RsaHandle(alias, id, rsa);
        if (publicKey instanceof ECPublicKey ec) return new EcHandle(alias, id, ec);
        throw new IllegalArgumentException("Unsupported AndroidKeyStore public key " + publicKey.getAlgorithm());
    }

    /** The stored key and authorization after checking {@code purpose}. */
    private static AndroidKeyStore.Entry authorize(Handle handle, String keyAlgorithm, int purpose)
            throws InvalidKeyException {
        if (!keyAlgorithm.equalsIgnoreCase(handle.getAlgorithm())) {
            throw new InvalidKeyException("Expected an AndroidKeyStore " + keyAlgorithm + " key");
        }
        AndroidKeyStore.Entry entry = AndroidKeyStore.resolvePrivate(handle);
        entry.authorization.checkPurpose(purpose);
        if (bits(entry.key) != entry.authorization.bits) {
            throw new InvalidKeyException("AndroidKeyStore key size does not match its authorization");
        }
        return entry;
    }

    // --- registration ----------------------------------------------------------------

    private static final String[][] SIGNATURES = {
        // name, key algorithm, digest, signature padding (null for ECDSA)
        {"NONEwithRSA", KEY_ALGORITHM_RSA, DIGEST_NONE, SIGNATURE_PADDING_RSA_PKCS1},
        {"MD5withRSA", KEY_ALGORITHM_RSA, DIGEST_MD5, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA1withRSA", KEY_ALGORITHM_RSA, DIGEST_SHA1, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA224withRSA", KEY_ALGORITHM_RSA, DIGEST_SHA224, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA256withRSA", KEY_ALGORITHM_RSA, DIGEST_SHA256, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA384withRSA", KEY_ALGORITHM_RSA, DIGEST_SHA384, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA512withRSA", KEY_ALGORITHM_RSA, DIGEST_SHA512, SIGNATURE_PADDING_RSA_PKCS1},
        {"SHA1withRSA/PSS", KEY_ALGORITHM_RSA, DIGEST_SHA1, SIGNATURE_PADDING_RSA_PSS},
        {"SHA224withRSA/PSS", KEY_ALGORITHM_RSA, DIGEST_SHA224, SIGNATURE_PADDING_RSA_PSS},
        {"SHA256withRSA/PSS", KEY_ALGORITHM_RSA, DIGEST_SHA256, SIGNATURE_PADDING_RSA_PSS},
        {"SHA384withRSA/PSS", KEY_ALGORITHM_RSA, DIGEST_SHA384, SIGNATURE_PADDING_RSA_PSS},
        {"SHA512withRSA/PSS", KEY_ALGORITHM_RSA, DIGEST_SHA512, SIGNATURE_PADDING_RSA_PSS},
        {"NONEwithECDSA", KEY_ALGORITHM_EC, DIGEST_NONE, null},
        {"SHA1withECDSA", KEY_ALGORITHM_EC, DIGEST_SHA1, null},
        {"SHA224withECDSA", KEY_ALGORITHM_EC, DIGEST_SHA224, null},
        {"SHA256withECDSA", KEY_ALGORITHM_EC, DIGEST_SHA256, null},
        {"SHA384withECDSA", KEY_ALGORITHM_EC, DIGEST_SHA384, null},
        {"SHA512withECDSA", KEY_ALGORITHM_EC, DIGEST_SHA512, null},
    };

    private static final Class<?>[] SIGNATURE_SPIS = {
        NoneRsa.class, Md5Rsa.class, Sha1Rsa.class, Sha224Rsa.class, Sha256Rsa.class, Sha384Rsa.class,
        Sha512Rsa.class, Sha1RsaPss.class, Sha224RsaPss.class, Sha256RsaPss.class, Sha384RsaPss.class,
        Sha512RsaPss.class, NoneEcdsa.class, Sha1Ecdsa.class, Sha224Ecdsa.class, Sha256Ecdsa.class,
        Sha384Ecdsa.class, Sha512Ecdsa.class,
    };

    private static final String[] RSA_CIPHERS = {
        "RSA/ECB/NoPadding", "RSA/ECB/PKCS1Padding", "RSA/ECB/OAEPPadding",
        "RSA/ECB/OAEPWithSHA-1AndMGF1Padding", "RSA/ECB/OAEPWithSHA-224AndMGF1Padding",
        "RSA/ECB/OAEPWithSHA-256AndMGF1Padding", "RSA/ECB/OAEPWithSHA-384AndMGF1Padding",
        "RSA/ECB/OAEPWithSHA-512AndMGF1Padding",
    };

    private static final Class<?>[] RSA_CIPHER_SPIS = {
        RsaNoPadding.class, RsaPkcs1.class, RsaOaep.class, RsaOaepSha1.class, RsaOaepSha224.class,
        RsaOaepSha256.class, RsaOaepSha384.class, RsaOaepSha512.class,
    };

    private static void service(Provider provider, String kind, String algorithm, Class<?> spi,
            Class<?> keyClass) {
        String name = kind + "." + algorithm;
        provider.put(name, spi.getName());
        provider.put(name + " SupportedKeyClasses", keyClass.getName());
    }

    /** Operations, ahead of providers which would probe a handle's encoding. */
    static void registerOperations(Provider provider) {
        for (int i = 0; i < SIGNATURES.length; i++) {
            Class<?> key = KEY_ALGORITHM_RSA.equals(SIGNATURES[i][1]) ? RsaHandle.class : EcHandle.class;
            service(provider, "Signature", SIGNATURES[i][0], SIGNATURE_SPIS[i], key);
        }
        for (int i = 0; i < RSA_CIPHERS.length; i++) {
            service(provider, "Cipher", RSA_CIPHERS[i], RSA_CIPHER_SPIS[i], RsaHandle.class);
            // Android's provider also answers the Bouncy Castle "RSA/None/..." names.
            provider.put("Alg.Alias.Cipher." + RSA_CIPHERS[i].replace("/ECB/", "/None/"), RSA_CIPHERS[i]);
        }
        service(provider, "KeyAgreement", "ECDH", Ecdh.class, EcHandle.class);
    }

    /** KeyFactory "RSA" and "EC" of the AndroidKeyStore provider: KeyInfo for its keys. */
    static void registerFactories(Provider provider) {
        provider.put("KeyFactory." + KEY_ALGORITHM_RSA, RsaFactory.class.getName());
        provider.put("KeyFactory." + KEY_ALGORITHM_EC, EcFactory.class.getName());
    }

    // --- Signature -------------------------------------------------------------------

    abstract static class KeystoreSignature extends SignatureSpi {
        private final String name;
        private final String keyAlgorithm;
        private final String digest;
        private final String padding;
        private Signature delegate;
        private Handle key;
        private boolean signed;
        private boolean limited;

        KeystoreSignature(int index) {
            this.name = SIGNATURES[index][0];
            this.keyAlgorithm = SIGNATURES[index][1];
            this.digest = SIGNATURES[index][2];
            this.padding = SIGNATURES[index][3];
        }

        private Signature platform(Key initKey, boolean sign) throws InvalidKeyException {
            for (Provider provider : Security.getProviders()) {
                if (!AndroidKeyStoreSecretKeys.platformCrypto(provider)) continue;
                try {
                    Signature signature = Signature.getInstance(name, provider);
                    if (sign) signature.initSign((PrivateKey) initKey);
                    else signature.initVerify((PublicKey) initKey);
                    return signature;
                } catch (NoSuchAlgorithmException | InvalidKeyException e) {
                    // Try the next platform provider.
                }
            }
            throw new InvalidKeyException("No platform signature for " + name);
        }

        @Override
        protected void engineInitSign(PrivateKey privateKey) throws InvalidKeyException {
            delegate = null;
            if (!(privateKey instanceof Handle handle)) {
                throw new InvalidKeyException("Expected an AndroidKeyStore private key");
            }
            AndroidKeyStore.Entry entry = authorize(handle, keyAlgorithm, PURPOSE_SIGN);
            Authorization policy = entry.authorization;
            if (!AndroidKeyStoreSecretKeys.contains(policy.digests, digest)) {
                throw new InvalidKeyException("Unauthorized signature digest " + digest);
            }
            if (padding != null && !AndroidKeyStoreSecretKeys.contains(policy.signaturePaddings, padding)) {
                throw new InvalidKeyException("Unauthorized signature padding " + padding);
            }
            delegate = platform(entry.key, true);
            key = handle;
            signed = false;
            limited = policy.limited();
        }

        @Override
        protected void engineInitVerify(PublicKey publicKey) throws InvalidKeyException {
            // Verification uses the public key in software, as on Android.
            delegate = platform(publicKey, false);
            key = null;
            signed = false;
        }

        private Signature operation() throws SignatureException {
            if (delegate == null) throw new SignatureException("Not initialized");
            if (signed && key != null) {
                try {
                    authorize(key, keyAlgorithm, PURPOSE_SIGN);
                } catch (InvalidKeyException e) {
                    throw new SignatureException(e);
                }
                signed = false;
            }
            return delegate;
        }

        @Override protected void engineUpdate(byte b) throws SignatureException { operation().update(b); }
        @Override protected void engineUpdate(byte[] b, int off, int len) throws SignatureException {
            operation().update(b, off, len);
        }
        @Override protected void engineUpdate(ByteBuffer input) {
            try {
                operation().update(input);
            } catch (SignatureException e) {
                throw new java.security.ProviderException(e);
            }
        }
        @Override protected byte[] engineSign() throws SignatureException {
            byte[] result = operation().sign();
            signed = true;
            if (limited) {
                try {
                    AndroidKeyStore.consumeUse(key.alias, key.id);
                } catch (InvalidKeyException e) {
                    throw new SignatureException(e);
                }
            }
            return result;
        }
        @Override protected boolean engineVerify(byte[] sig) throws SignatureException {
            return operation().verify(sig);
        }
        @Override protected void engineSetParameter(AlgorithmParameterSpec params)
                throws InvalidAlgorithmParameterException {
            // As AndroidKeyStoreSignatureSpiBase: keystore signatures take no parameters (PSS
            // uses MGF1 with the signature digest and a salt of the digest's length).
            throw new UnsupportedOperationException();
        }
        @Override protected AlgorithmParameters engineGetParameters() {
            return delegate == null ? null : delegate.getParameters();
        }
        @Override @SuppressWarnings("deprecation") protected void engineSetParameter(String param, Object value) {
            throw new InvalidParameterException("Unsupported parameter " + param);
        }
        @Override @SuppressWarnings("deprecation") protected Object engineGetParameter(String param) {
            return null;
        }
    }

    public static final class NoneRsa extends KeystoreSignature { public NoneRsa() { super(0); } }
    public static final class Md5Rsa extends KeystoreSignature { public Md5Rsa() { super(1); } }
    public static final class Sha1Rsa extends KeystoreSignature { public Sha1Rsa() { super(2); } }
    public static final class Sha224Rsa extends KeystoreSignature { public Sha224Rsa() { super(3); } }
    public static final class Sha256Rsa extends KeystoreSignature { public Sha256Rsa() { super(4); } }
    public static final class Sha384Rsa extends KeystoreSignature { public Sha384Rsa() { super(5); } }
    public static final class Sha512Rsa extends KeystoreSignature { public Sha512Rsa() { super(6); } }
    public static final class Sha1RsaPss extends KeystoreSignature { public Sha1RsaPss() { super(7); } }
    public static final class Sha224RsaPss extends KeystoreSignature { public Sha224RsaPss() { super(8); } }
    public static final class Sha256RsaPss extends KeystoreSignature { public Sha256RsaPss() { super(9); } }
    public static final class Sha384RsaPss extends KeystoreSignature { public Sha384RsaPss() { super(10); } }
    public static final class Sha512RsaPss extends KeystoreSignature { public Sha512RsaPss() { super(11); } }
    public static final class NoneEcdsa extends KeystoreSignature { public NoneEcdsa() { super(12); } }
    public static final class Sha1Ecdsa extends KeystoreSignature { public Sha1Ecdsa() { super(13); } }
    public static final class Sha224Ecdsa extends KeystoreSignature { public Sha224Ecdsa() { super(14); } }
    public static final class Sha256Ecdsa extends KeystoreSignature { public Sha256Ecdsa() { super(15); } }
    public static final class Sha384Ecdsa extends KeystoreSignature { public Sha384Ecdsa() { super(16); } }
    public static final class Sha512Ecdsa extends KeystoreSignature { public Sha512Ecdsa() { super(17); } }

    // --- Cipher ----------------------------------------------------------------------

    abstract static class RsaCipher extends CipherSpi {
        private final String transformation;
        private final String padding;
        private final String oaepDigest;  // null: from OAEPParameterSpec, else SHA-1
        private Cipher delegate;

        RsaCipher(int index) {
            transformation = RSA_CIPHERS[index];
            String scheme = transformation.substring("RSA/ECB/".length());
            if (scheme.equals("NoPadding")) {
                padding = ENCRYPTION_PADDING_NONE; oaepDigest = null;
            } else if (scheme.equals("PKCS1Padding")) {
                padding = ENCRYPTION_PADDING_RSA_PKCS1; oaepDigest = null;
            } else if (scheme.equals("OAEPPadding")) {
                padding = ENCRYPTION_PADDING_RSA_OAEP; oaepDigest = null;
            } else {
                padding = ENCRYPTION_PADDING_RSA_OAEP;
                oaepDigest = scheme.substring("OAEPWith".length(), scheme.indexOf("AndMGF1Padding"));
            }
        }

        @Override protected void engineSetMode(String mode) throws NoSuchAlgorithmException {
            // "RSA/None/..." (the Bouncy Castle name) is the same single-block mode.
            if (!"ECB".equalsIgnoreCase(mode) && !"NONE".equalsIgnoreCase(mode)) throw new NoSuchAlgorithmException(mode);
        }
        @Override protected void engineSetPadding(String name) throws NoSuchPaddingException {
            if (!transformation.toUpperCase(java.util.Locale.ROOT).endsWith("/" + name.toUpperCase(java.util.Locale.ROOT))) {
                throw new NoSuchPaddingException(name);
            }
        }

        private Cipher platform(int opmode, Key key, AlgorithmParameterSpec spec, AlgorithmParameters params,
                SecureRandom random) throws InvalidKeyException, InvalidAlgorithmParameterException {
            InvalidAlgorithmParameterException parameterFailure = null;
            for (Provider provider : Security.getProviders()) {
                if (!AndroidKeyStoreSecretKeys.platformCrypto(provider)) continue;
                try {
                    Cipher cipher = Cipher.getInstance(transformation, provider);
                    if (params != null) cipher.init(opmode, key, params, random);
                    else cipher.init(opmode, key, spec, random);
                    return cipher;
                } catch (NoSuchAlgorithmException | NoSuchPaddingException | InvalidKeyException e) {
                    // Try the next platform provider.
                } catch (InvalidAlgorithmParameterException e) {
                    parameterFailure = e;
                }
            }
            if (parameterFailure != null) throw parameterFailure;
            throw new InvalidKeyException("No platform cipher for " + transformation);
        }

        /** The keystore key of the current operation and its purpose; null for a public key. */
        private Handle handle;
        private int purpose;
        private boolean finished;
        private boolean limited;

        private void init(int opmode, Key key, AlgorithmParameterSpec spec, AlgorithmParameters params,
                SecureRandom random) throws InvalidKeyException, InvalidAlgorithmParameterException {
            delegate = null;
            handle = null;
            finished = false;
            limited = false;
            if (!(key instanceof Handle handle)) {
                // Public-key encryption and wrapping are software operations, as on Android.
                delegate = platform(opmode, key, spec, params, random);
                return;
            }
            if (opmode != Cipher.DECRYPT_MODE && opmode != Cipher.UNWRAP_MODE) {
                // A raw private-key operation, as Android's: signing with NoPadding or PKCS#1.
                if (ENCRYPTION_PADDING_RSA_OAEP.equals(padding)) {
                    throw new InvalidKeyException("OAEP encryption needs the public key");
                }
                AndroidKeyStore.Entry entry = authorize(handle, KEY_ALGORITHM_RSA, PURPOSE_SIGN);
                Authorization policy = entry.authorization;
                if (!AndroidKeyStoreSecretKeys.contains(policy.digests, DIGEST_NONE)) {
                    throw new InvalidKeyException("Raw RSA signing needs the NONE digest");
                }
                boolean authorized = ENCRYPTION_PADDING_NONE.equals(padding)
                        ? AndroidKeyStoreSecretKeys.contains(policy.paddings, ENCRYPTION_PADDING_NONE)
                        : AndroidKeyStoreSecretKeys.contains(policy.signaturePaddings, SIGNATURE_PADDING_RSA_PKCS1);
                if (!authorized) throw new InvalidKeyException("Unauthorized signature padding " + padding);
                delegate = platform(opmode, entry.key, spec, params, random);
                this.handle = handle;
                purpose = PURPOSE_SIGN;
                limited = policy.limited();
                return;
            }
            AndroidKeyStore.Entry entry = authorize(handle, KEY_ALGORITHM_RSA, PURPOSE_DECRYPT);
            Authorization policy = entry.authorization;
            if (!AndroidKeyStoreSecretKeys.contains(policy.paddings, padding)) {
                throw new InvalidKeyException("Unauthorized encryption padding " + padding);
            }
            if (ENCRYPTION_PADDING_RSA_OAEP.equals(padding)) {
                if (spec != null && !(spec instanceof OAEPParameterSpec)) {
                    throw new InvalidAlgorithmParameterException("Unsupported OAEP parameters: " + spec);
                }
                OAEPParameterSpec oaep = spec instanceof OAEPParameterSpec given ? given : null;
                if (oaep == null && params != null) {
                    try {
                        oaep = params.getParameterSpec(OAEPParameterSpec.class);
                    } catch (java.security.spec.InvalidParameterSpecException e) {
                        throw new InvalidAlgorithmParameterException(e);
                    }
                }
                if (oaep == null) {
                    // Android's keystore default: MGF1 with SHA-1, whatever the platform's
                    // provider would choose (Conscrypt uses the OAEP digest).
                    oaep = new OAEPParameterSpec(oaepDigest != null ? oaepDigest : DIGEST_SHA1, "MGF1",
                            java.security.spec.MGF1ParameterSpec.SHA1, javax.crypto.spec.PSource.PSpecified.DEFAULT);
                }
                String digest = oaep.getDigestAlgorithm();
                if (!AndroidKeyStoreSecretKeys.contains(policy.digests, digest)) {
                    throw new InvalidKeyException("Unauthorized OAEP digest " + digest);
                }
                if (!(oaep.getMGFParameters() instanceof java.security.spec.MGF1ParameterSpec mgf1)) {
                    throw new InvalidAlgorithmParameterException("Unsupported OAEP mask generation function");
                }
                String mgf1Digest = mgf1.getDigestAlgorithm();
                if (!DIGEST_SHA1.equalsIgnoreCase(mgf1Digest)
                        && !AndroidKeyStoreSecretKeys.contains(policy.mgf1Digests, mgf1Digest)) {
                    throw new InvalidKeyException("Unauthorized OAEP MGF1 digest " + mgf1Digest);
                }
                // KeyMint has no OAEP label: only the default (empty) encoding input.
                if (!(oaep.getPSource() instanceof javax.crypto.spec.PSource.PSpecified label)
                        || label.getValue().length != 0) {
                    throw new InvalidAlgorithmParameterException("Unsupported OAEP label (PSource)");
                }
                delegate = platform(opmode, entry.key, oaep, null, random);
                this.handle = handle;
                purpose = PURPOSE_DECRYPT;
                return;
            }
            if (spec != null || params != null) {
                throw new InvalidAlgorithmParameterException("Unexpected parameters for " + transformation);
            }
            delegate = platform(opmode, entry.key, null, null, random);
            this.handle = handle;
            purpose = PURPOSE_DECRYPT;
            limited = policy.limited();
        }

        @Override protected void engineInit(int opmode, Key key, SecureRandom random) throws InvalidKeyException {
            try {
                init(opmode, key, null, null, random);
            } catch (InvalidAlgorithmParameterException e) {
                throw new InvalidKeyException(e);
            }
        }
        @Override protected void engineInit(int opmode, Key key, AlgorithmParameterSpec params, SecureRandom random)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            init(opmode, key, params, null, random);
        }
        @Override protected void engineInit(int opmode, Key key, AlgorithmParameters params, SecureRandom random)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            init(opmode, key, null, params, random);
        }

        /** A reused instance opens a new keystore operation: authorize it again. */
        private Cipher operation() {
            if (delegate == null) throw new IllegalStateException("Not initialized");
            if (finished && handle != null) {
                try {
                    authorize(handle, KEY_ALGORITHM_RSA, purpose);
                } catch (InvalidKeyException e) {
                    throw new java.security.ProviderException(e);
                }
            }
            finished = false;
            return delegate;
        }

        /** The operation finished: record the use of a key with a usage count. */
        private void finish() {
            finished = true;
            if (!limited) return;
            try {
                AndroidKeyStore.consumeUse(handle.alias, handle.id);
            } catch (InvalidKeyException e) {
                throw new java.security.ProviderException(e);
            }
        }

        @Override protected int engineGetBlockSize() { return 0; }
        @Override protected int engineGetOutputSize(int len) { return operation().getOutputSize(len); }
        @Override protected byte[] engineGetIV() { return null; }
        @Override protected AlgorithmParameters engineGetParameters() {
            return delegate == null ? null : delegate.getParameters();
        }
        @Override protected byte[] engineUpdate(byte[] input, int offset, int len) {
            return operation().update(input, offset, len);
        }
        @Override protected int engineUpdate(byte[] input, int offset, int len, byte[] output, int outOffset)
                throws ShortBufferException {
            return operation().update(input, offset, len, output, outOffset);
        }
        @Override protected byte[] engineDoFinal(byte[] input, int offset, int len)
                throws IllegalBlockSizeException, BadPaddingException {
            Cipher cipher = operation();
            byte[] result = input == null ? cipher.doFinal() : cipher.doFinal(input, offset, len);
            finish();
            return result;
        }
        @Override protected int engineDoFinal(byte[] input, int offset, int len, byte[] output, int outOffset)
                throws ShortBufferException, IllegalBlockSizeException, BadPaddingException {
            Cipher cipher = operation();
            int written = input == null ? cipher.doFinal(output, outOffset)
                    : cipher.doFinal(input, offset, len, output, outOffset);
            finish();
            return written;
        }
        @Override protected byte[] engineWrap(Key key) throws IllegalBlockSizeException, InvalidKeyException {
            byte[] result = operation().wrap(key);
            finish();
            return result;
        }
        @Override protected Key engineUnwrap(byte[] wrapped, String algorithm, int type)
                throws InvalidKeyException, NoSuchAlgorithmException {
            Key result = operation().unwrap(wrapped, algorithm, type);
            finish();
            return result;
        }
    }

    public static final class RsaNoPadding extends RsaCipher { public RsaNoPadding() { super(0); } }
    public static final class RsaPkcs1 extends RsaCipher { public RsaPkcs1() { super(1); } }
    public static final class RsaOaep extends RsaCipher { public RsaOaep() { super(2); } }
    public static final class RsaOaepSha1 extends RsaCipher { public RsaOaepSha1() { super(3); } }
    public static final class RsaOaepSha224 extends RsaCipher { public RsaOaepSha224() { super(4); } }
    public static final class RsaOaepSha256 extends RsaCipher { public RsaOaepSha256() { super(5); } }
    public static final class RsaOaepSha384 extends RsaCipher { public RsaOaepSha384() { super(6); } }
    public static final class RsaOaepSha512 extends RsaCipher { public RsaOaepSha512() { super(7); } }

    // --- KeyAgreement ----------------------------------------------------------------

    public static final class Ecdh extends KeyAgreementSpi {
        private KeyAgreement delegate;
        private Handle handle;
        private boolean finished;
        private boolean limited;

        @Override protected void engineInit(Key key, SecureRandom random) throws InvalidKeyException {
            delegate = null;
            if (!(key instanceof Handle handle)) throw new InvalidKeyException("Expected an AndroidKeyStore EC key");
            AndroidKeyStore.Entry entry = authorize(handle, KEY_ALGORITHM_EC, PURPOSE_AGREE_KEY);
            for (Provider provider : Security.getProviders()) {
                if (!AndroidKeyStoreSecretKeys.platformCrypto(provider)) continue;
                try {
                    KeyAgreement agreement = KeyAgreement.getInstance("ECDH", provider);
                    agreement.init(entry.key, random);
                    delegate = agreement;
                    this.handle = handle;
                    finished = false;
                    limited = entry.authorization.limited();
                    return;
                } catch (NoSuchAlgorithmException | InvalidKeyException e) {
                    // Try the next platform provider.
                }
            }
            throw new InvalidKeyException("No platform ECDH");
        }

        @Override protected void engineInit(Key key, AlgorithmParameterSpec params, SecureRandom random)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            if (params != null) throw new InvalidAlgorithmParameterException("ECDH has no parameters");
            engineInit(key, random);
        }

        /** A reused instance opens a new keystore operation: authorize it again. */
        private KeyAgreement operation() {
            if (delegate == null) throw new IllegalStateException("Not initialized");
            if (finished) {
                try {
                    authorize(handle, KEY_ALGORITHM_EC, PURPOSE_AGREE_KEY);
                } catch (InvalidKeyException e) {
                    throw new IllegalStateException(e);
                }
                finished = false;
            }
            return delegate;
        }

        @Override protected Key engineDoPhase(Key key, boolean lastPhase)
                throws InvalidKeyException, IllegalStateException {
            return operation().doPhase(key, lastPhase);
        }
        @Override protected byte[] engineGenerateSecret() {
            byte[] secret = operation().generateSecret();
            finish();
            return secret;
        }
        @Override protected int engineGenerateSecret(byte[] secret, int offset) throws ShortBufferException {
            int written = operation().generateSecret(secret, offset);
            finish();
            return written;
        }
        @Override protected SecretKey engineGenerateSecret(String algorithm)
                throws NoSuchAlgorithmException, InvalidKeyException {
            SecretKey secret = operation().generateSecret(algorithm);
            finish();
            return secret;
        }

        /** The agreement finished: record the use of a key with a usage count. */
        private void finish() {
            finished = true;
            if (!limited) return;
            try {
                AndroidKeyStore.consumeUse(handle.alias, handle.id);
            } catch (InvalidKeyException e) {
                throw new IllegalStateException(e);
            }
        }
    }

    // --- KeyFactory ------------------------------------------------------------------

    abstract static class KeystoreKeyFactory extends KeyFactorySpi {
        private final String algorithm;

        KeystoreKeyFactory(String algorithm) { this.algorithm = algorithm; }

        @Override protected PublicKey engineGeneratePublic(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("To generate a key pair in Android Keystore, use KeyPairGenerator"
                    + " initialized with " + KeyGenParameterSpec.class.getName());
        }

        @Override protected PrivateKey engineGeneratePrivate(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("To generate a key pair in Android Keystore, use KeyPairGenerator"
                    + " initialized with " + KeyGenParameterSpec.class.getName());
        }

        @Override @SuppressWarnings("unchecked")
        protected <T extends KeySpec> T engineGetKeySpec(Key key, Class<T> type) throws InvalidKeySpecException {
            if (key instanceof Handle handle) {
                if (!KeyInfo.class.equals(type)) {
                    throw new InvalidKeySpecException("Key material export of Android Keystore private keys"
                            + " is not supported");
                }
                try {
                    return (T) AndroidKeyStore.resolvePrivate(handle).authorization.keyInfo(handle.alias);
                } catch (InvalidKeyException e) {
                    throw new InvalidKeySpecException(e);
                }
            }
            if (key instanceof PublicKey) {
                for (Provider provider : Security.getProviders()) {
                    if (!AndroidKeyStoreSecretKeys.platformCrypto(provider)) continue;
                    try {
                        return KeyFactory.getInstance(algorithm, provider).getKeySpec(key, type);
                    } catch (NoSuchAlgorithmException | InvalidKeySpecException e) {
                        // Try the next platform provider.
                    }
                }
            }
            throw new InvalidKeySpecException("Unsupported key " + (key == null ? null : key.getClass().getName()));
        }

        @Override protected Key engineTranslateKey(Key key) throws InvalidKeyException {
            if (key instanceof Handle) return key;
            throw new InvalidKeyException("To import a key into Android Keystore, use KeyStore.setEntry");
        }
    }

    public static final class RsaFactory extends KeystoreKeyFactory {
        public RsaFactory() { super(KEY_ALGORITHM_RSA); }
    }

    public static final class EcFactory extends KeystoreKeyFactory {
        public EcFactory() { super(KEY_ALGORITHM_EC); }
    }
}
