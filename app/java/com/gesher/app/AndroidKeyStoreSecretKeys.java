/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import android.security.keystore.KeyExpiredException;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyInfo;
import android.security.keystore.KeyNotYetValidException;
import android.security.keystore.KeyProperties;
import android.security.keystore.KeyProtection;
import android.security.keystore.UserAuthArgs;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.NotSerializableException;
import java.io.ObjectOutputStream;
import java.nio.ByteBuffer;
import java.security.AlgorithmParameters;
import java.security.InvalidAlgorithmParameterException;
import java.security.InvalidKeyException;
import java.security.Key;
import java.security.NoSuchAlgorithmException;
import java.security.Provider;
import java.security.ProviderException;
import java.security.SecureRandom;
import java.security.Security;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.KeySpec;
import java.util.Date;
import java.util.UUID;
import java.util.function.IntFunction;

import javax.crypto.BadPaddingException;
import javax.crypto.Cipher;
import javax.crypto.CipherSpi;
import javax.crypto.IllegalBlockSizeException;
import javax.crypto.Mac;
import javax.crypto.MacSpi;
import javax.crypto.SecretKey;
import javax.crypto.SecretKeyFactorySpi;
import javax.crypto.ShortBufferException;

import static android.security.keystore.KeyProperties.*;

/** In-process software operations for symmetric keys stored with an Android authorization. */
final class AndroidKeyStoreSecretKeys {
    private AndroidKeyStoreSecretKeys() {}

    private static final String[] HMAC_ALGORITHMS = {
        KEY_ALGORITHM_HMAC_SHA1, KEY_ALGORITHM_HMAC_SHA224, KEY_ALGORITHM_HMAC_SHA256,
        KEY_ALGORITHM_HMAC_SHA384, KEY_ALGORITHM_HMAC_SHA512
    };
    private static final String[] HMAC_DIGESTS = {
        DIGEST_SHA1, DIGEST_SHA224, DIGEST_SHA256, DIGEST_SHA384, DIGEST_SHA512
    };

    static void registerFactories(Provider provider) {
        service(provider, "SecretKeyFactory", KEY_ALGORITHM_AES, Factory.class);
        for (String algorithm : HMAC_ALGORITHMS) {
            service(provider, "SecretKeyFactory", algorithm, Factory.class);
        }
    }

    static void registerOperations(Provider provider) {
        service(provider, "Cipher", "AES/ECB/NoPadding", Ecb.class);
        service(provider, "Cipher", "AES/ECB/PKCS7Padding", EcbPkcs7.class);
        service(provider, "Cipher", "AES/CBC/NoPadding", Cbc.class);
        service(provider, "Cipher", "AES/CBC/PKCS7Padding", CbcPkcs7.class);
        service(provider, "Cipher", "AES/CTR/NoPadding", Ctr.class);
        service(provider, "Cipher", "AES/GCM/NoPadding", Gcm.class);
        // JCA's names for the PKCS7 rule with AES (PKCS5Padding, and "AES" for ECB with it),
        // so a key that was raw before authorizations existed (docs/keystore.md) still
        // decrypts with the transformation that encrypted with it.
        provider.put("Alg.Alias.Cipher.AES/ECB/PKCS5Padding", "AES/ECB/PKCS7Padding");
        provider.put("Alg.Alias.Cipher.AES/CBC/PKCS5Padding", "AES/CBC/PKCS7Padding");
        provider.put("Alg.Alias.Cipher.AES", "AES/ECB/PKCS7Padding");
        Class<?>[] macs = {Hmac1.class, Hmac224.class, Hmac256.class, Hmac384.class, Hmac512.class};
        for (int i = 0; i < HMAC_ALGORITHMS.length; i++) {
            service(provider, "Mac", HMAC_ALGORITHMS[i], macs[i]);
        }
    }

    private static void service(Provider provider, String kind, String algorithm, Class<?> spi) {
        String name = kind + "." + algorithm;
        provider.put(name, spi.getName());
        provider.put(name + " SupportedKeyClasses", StoredKey.class.getName());
    }

    private static String hmacDigest(String algorithm) throws InvalidAlgorithmParameterException {
        if (KEY_ALGORITHM_AES.equalsIgnoreCase(algorithm)) return null;
        for (int i = 0; i < HMAC_ALGORITHMS.length; i++) {
            if (HMAC_ALGORITHMS[i].equalsIgnoreCase(algorithm)) return HMAC_DIGESTS[i];
        }
        throw new InvalidAlgorithmParameterException("Unsupported secret key algorithm " + algorithm);
    }

    static String canonicalAlgorithm(String algorithm) throws InvalidAlgorithmParameterException {
        if (hmacDigest(algorithm) == null) return KEY_ALGORITHM_AES;
        for (String name : HMAC_ALGORITHMS) {
            if (name.equalsIgnoreCase(algorithm)) return name;
        }
        throw new AssertionError(algorithm);
    }

    /**
     * The authorization of a symmetric key stored before authorizations existed: the
     * operations the raw key was usable for, as Android's legacy keys keep theirs. AES:
     * encrypt and decrypt with every block mode and padding, a caller-provided IV allowed
     * (randomized encryption not required). HMAC: sign and verify with the key's digest.
     * Null for another algorithm.
     */
    static Authorization legacy(String algorithm, int bits, UUID id) {
        String digest;
        try {
            digest = hmacDigest(algorithm);
        } catch (InvalidAlgorithmParameterException e) {
            return null;
        }
        if (digest == null) {
            if (!validSize(KEY_ALGORITHM_AES, bits)) return null;
            return new Authorization(id, bits, ORIGIN_UNKNOWN, PURPOSE_ENCRYPT | PURPOSE_DECRYPT,
                    new String[] {BLOCK_MODE_ECB, BLOCK_MODE_CBC, BLOCK_MODE_CTR, BLOCK_MODE_GCM},
                    new String[] {ENCRYPTION_PADDING_NONE, ENCRYPTION_PADDING_PKCS7},
                    new String[0], new String[0], false, null, null, null);
        }
        if (bits <= 0) return null;
        return new Authorization(id, bits, ORIGIN_UNKNOWN, PURPOSE_SIGN | PURPOSE_VERIFY,
                new String[0], new String[0], new String[0], new String[] {digest}, false, null, null, null);
    }

    static boolean validSize(String algorithm, int bits) {
        if (KEY_ALGORITHM_AES.equalsIgnoreCase(algorithm)) {
            return bits == 128 || bits == 192 || bits == 256;
        }
        return bits >= 64 && bits <= 512 && bits % 8 == 0;
    }

    /**
     * User authentication, as Android's KeyStore2ParameterUtils.addUserAuthArgs decides it on
     * a device without enrolled biometrics and without a secure lock screen (gatekeeper's root
     * secure user id 0), which is what Gesher reports: no biometric authenticator (ADR 0091)
     * and {@code KeyguardManager.isDeviceSecure() == false}. Gesher's software keystore
     * cannot bind a key to an authentication either, so no key requiring one is created:
     * a key usable without the authentication would claim a protection that does not exist.
     * KeyGenerator and KeyPairGenerator initialization wrap the exception in an
     * InvalidAlgorithmParameterException, KeyStore.setEntry in a KeyStoreException, as
     * Android's provider does.
     *
     * @throws IllegalStateException with Android's message for the requested authenticators
     */
    static void checkUserAuthentication(UserAuthArgs auth) {
        if (!auth.isUserAuthenticationRequired()) return;
        int type = auth.getUserAuthenticationType();
        if (type == (AUTH_BIOMETRIC_STRONG | AUTH_DEVICE_CREDENTIAL)) {
            if (auth.getBoundToSpecificSecureUserId() != 0) {
                throw new IllegalStateException("The Gesher software keystore cannot bind a key to"
                        + " a secure user id");
            }
            throw new IllegalStateException(NO_SECURE_LOCK_SCREEN);
        }
        if ((type & AUTH_BIOMETRIC_STRONG) != 0) {
            throw new IllegalStateException("At least one biometric must be enrolled to create keys"
                    + " requiring user authentication for every use");
        }
        if ((type & AUTH_DEVICE_CREDENTIAL) != 0) throw new IllegalStateException(NO_SECURE_LOCK_SCREEN);
        throw new IllegalStateException("Invalid or no authentication type specified.");
    }

    private static final String NO_SECURE_LOCK_SCREEN =
            "Secure lock screen must be enabled to create keys requiring user authentication";

    /**
     * Protections Gesher's software keystore cannot provide, refused when the key is
     * requested: trusted user presence and confirmation (no StrongBox, no confirmation UI),
     * an unlocked-device binding (the Windows session lock is not connected to the keystore;
     * docs/keystore.md), and the platform's critical-to-device-encryption flag.
     * Authentication itself is {@link #checkUserAuthentication}, checked first.
     */
    static void validateProtection(UserAuthArgs auth, boolean critical)
            throws InvalidAlgorithmParameterException {
        if (auth.isUserConfirmationRequired() || auth.isUserPresenceRequired()
                || auth.isUnlockedDeviceRequired() || critical) {
            throw new InvalidAlgorithmParameterException(
                    "The Gesher software keystore cannot enforce this authentication policy");
        }
    }

    /** {@link #checkUserAuthentication} and {@link #validateProtection} for a key generator. */
    static void validateGeneration(UserAuthArgs auth, boolean critical)
            throws InvalidAlgorithmParameterException {
        try {
            checkUserAuthentication(auth);
        } catch (IllegalStateException e) {
            throw new InvalidAlgorithmParameterException(e);
        }
        validateProtection(auth, critical);
    }

    static Authorization generated(String algorithm, int bits, KeyGenParameterSpec spec)
            throws InvalidAlgorithmParameterException {
        // A StrongBox request is refused by generateKey (StrongBoxUnavailableException), as
        // Android's AndroidKeyStoreKeyGeneratorSpi; initialization accepts it.
        validateGeneration(spec, spec.isCriticalToDeviceEncryption());
        if (spec.getNamespace() != NAMESPACE_APPLICATION || spec.getAttestationChallenge() != null
                || spec.getAttestKeyAlias() != null || spec.getAlgorithmParameterSpec() != null) {
            throw new InvalidAlgorithmParameterException(
                    "Unsupported namespace, attestation or algorithm parameters for a secret key");
        }
        return authorization(algorithm, bits, ORIGIN_GENERATED, spec.getPurposes(),
                spec.getBlockModes(), spec.getEncryptionPaddings(), spec.getSignaturePaddings(),
                spec.isDigestsSpecified() ? spec.getDigests() : null,
                spec.isRandomizedEncryptionRequired(), spec.getKeyValidityStart(),
                spec.getKeyValidityForOriginationEnd(), spec.getKeyValidityForConsumptionEnd())
                .withUses(spec.getMaxUsageCount());
    }

    static Authorization imported(String algorithm, int bits, KeyProtection spec)
            throws InvalidAlgorithmParameterException {
        validateImportProtection(spec);
        return authorization(algorithm, bits, ORIGIN_IMPORTED, spec.getPurposes(),
                spec.getBlockModes(), spec.getEncryptionPaddings(), spec.getSignaturePaddings(),
                spec.isDigestsSpecified() ? spec.getDigests() : null,
                spec.isRandomizedEncryptionRequired(), spec.getKeyValidityStart(),
                spec.getKeyValidityForOriginationEnd(), spec.getKeyValidityForConsumptionEnd())
                .withUses(spec.getMaxUsageCount()).forNewKey();
    }

    /**
     * @throws IllegalStateException for user authentication, which KeyStore.setEntry reports
     *     as a KeyStoreException caused by it, as Android's provider
     */
    static void validateImportProtection(KeyProtection spec) throws InvalidAlgorithmParameterException {
        checkUserAuthentication(spec);
        validateProtection(spec, spec.isCriticalToDeviceEncryption());
        if (spec.isStrongBoxBacked() || spec.isRollbackResistant()) {
            throw new InvalidAlgorithmParameterException(
                    "The Gesher software keystore cannot enforce this hardware protection");
        }
    }

    private static Authorization authorization(String algorithm, int bits, int origin, int purposes,
            String[] modes, String[] paddings, String[] signatures, String[] digests,
            boolean randomized, Date start, Date originationEnd, Date consumptionEnd)
            throws InvalidAlgorithmParameterException {
        try {
            KeyProperties.Purpose.allToKeymaster(purposes);
            KeyProperties.BlockMode.allToKeymaster(modes);
            KeyProperties.EncryptionPadding.allToKeymaster(paddings);
            if (signatures.length != 0) {
                throw new InvalidAlgorithmParameterException(
                        "Signature paddings not supported for symmetric keys");
            }
            if ((purposes & PURPOSE_ENCRYPT) != 0 && randomized && contains(modes, BLOCK_MODE_ECB)) {
                throw new InvalidAlgorithmParameterException(
                        "Randomized encryption required but ECB was specified");
            }
            String hmacDigest = hmacDigest(algorithm);
            if (digests != null) {
                int[] digestIds = KeyProperties.Digest.allToKeymaster(digests);
                if (hmacDigest != null && (digestIds.length != 1
                        || digestIds[0] != KeyProperties.Digest.toKeymaster(hmacDigest))) {
                    throw new InvalidAlgorithmParameterException(
                            "Only " + hmacDigest + " is supported for " + algorithm);
                }
            }
            String[] actualDigests = hmacDigest != null ? new String[] {hmacDigest}
                    : digests != null ? canonical(digests, KeyProperties.Digest::toKeymaster,
                            KeyProperties.Digest::fromKeymaster) : new String[0];
            return new Authorization(null, bits, origin, purposes,
                    canonical(modes, KeyProperties.BlockMode::toKeymaster,
                            KeyProperties.BlockMode::fromKeymaster),
                    canonical(paddings, KeyProperties.EncryptionPadding::toKeymaster,
                            KeyProperties.EncryptionPadding::fromKeymaster),
                    new String[0], actualDigests, randomized, start, originationEnd, consumptionEnd);
        } catch (IllegalArgumentException e) {
            throw new InvalidAlgorithmParameterException(e);
        }
    }

    static String[] canonical(String[] names, java.util.function.ToIntFunction<String> id,
            IntFunction<String> name) {
        String[] result = new String[names.length];
        for (int i = 0; i < result.length; i++) result[i] = name.apply(id.applyAsInt(names[i]));
        return result;
    }

    static final class Authorization {
        final UUID id;
        final int bits;
        final int origin;
        final int purposes;
        final String[] modes;
        final String[] paddings;
        final String[] signaturePaddings;
        final String[] digests;
        /** OAEP MGF1 digests beyond SHA-1, which every OAEP key allows (KeyGenParameterSpec, API 34). */
        final String[] mgf1Digests;
        final boolean randomized;
        final Date start;
        final Date originationEnd;
        final Date consumptionEnd;
        /**
         * The uses left (KeyMint's USAGE_COUNT_LIMIT as keystore2 keeps it: the remaining
         * count), or {@link KeyProperties#UNRESTRICTED_USAGE_COUNT}. Never 0: the key is
         * deleted with its last use.
         */
        final int uses;

        Authorization(UUID id, int bits, int origin, int purposes, String[] modes,
                String[] paddings, String[] signaturePaddings, String[] digests, boolean randomized,
                Date start, Date originationEnd, Date consumptionEnd) {
            this(id, bits, origin, purposes, modes, paddings, signaturePaddings, digests, new String[0],
                    randomized, start, originationEnd, consumptionEnd, UNRESTRICTED_USAGE_COUNT);
        }

        Authorization(UUID id, int bits, int origin, int purposes, String[] modes,
                String[] paddings, String[] signaturePaddings, String[] digests, String[] mgf1Digests,
                boolean randomized, Date start, Date originationEnd, Date consumptionEnd, int uses) {
            this.uses = uses;
            this.mgf1Digests = mgf1Digests;
            this.id = id;
            this.bits = bits;
            this.origin = origin;
            this.purposes = purposes;
            this.modes = modes;
            this.paddings = paddings;
            this.signaturePaddings = signaturePaddings;
            this.digests = digests;
            this.randomized = randomized;
            this.start = start;
            this.originationEnd = originationEnd;
            this.consumptionEnd = consumptionEnd;
        }

        Authorization forNewKey() {
            return withId(UUID.randomUUID());
        }

        Authorization withId(UUID newId) {
            return new Authorization(newId, bits, origin, purposes, modes, paddings,
                    signaturePaddings, digests, mgf1Digests, randomized, start, originationEnd, consumptionEnd,
                    uses);
        }

        Authorization withBits(int keyBits) {
            return new Authorization(id, keyBits, origin, purposes, modes, paddings,
                    signaturePaddings, digests, mgf1Digests, randomized, start, originationEnd, consumptionEnd,
                    uses);
        }

        Authorization withMgf1Digests(String[] digests) {
            return new Authorization(id, bits, origin, purposes, modes, paddings,
                    signaturePaddings, this.digests, digests, randomized, start, originationEnd, consumptionEnd,
                    uses);
        }

        /** {@code count}: KeyGenParameterSpec/KeyProtection getMaxUsageCount(). */
        Authorization withUses(int count) throws InvalidAlgorithmParameterException {
            if (count != UNRESTRICTED_USAGE_COUNT && count <= 0) {
                throw new InvalidAlgorithmParameterException("Invalid maximum usage count " + count);
            }
            return new Authorization(id, bits, origin, purposes, modes, paddings,
                    signaturePaddings, digests, mgf1Digests, randomized, start, originationEnd, consumptionEnd,
                    count);
        }

        boolean limited() {
            return uses != UNRESTRICTED_USAGE_COUNT;
        }

        /** After one use of a key with more than one left. */
        Authorization usedOnce() {
            if (uses <= 1) throw new IllegalStateException("The last use deletes the key");
            return new Authorization(id, bits, origin, purposes, modes, paddings,
                    signaturePaddings, digests, mgf1Digests, randomized, start, originationEnd, consumptionEnd,
                    uses - 1);
        }

        /**
         * KeyMint's ACTIVE_DATETIME applies to every purpose, ORIGINATION_EXPIRE_DATETIME to
         * encryption and signing, USAGE_EXPIRE_DATETIME to decryption and verification.
         */
        void checkPurpose(int purpose) throws InvalidKeyException {
            if ((purposes & purpose) == 0) throw new InvalidKeyException("Unauthorized key purpose");
            Date now = new Date();
            if (start != null && now.before(start)) throw new KeyNotYetValidException();
            Date end = purpose == PURPOSE_ENCRYPT || purpose == PURPOSE_SIGN ? originationEnd
                    : purpose == PURPOSE_DECRYPT || purpose == PURPOSE_VERIFY ? consumptionEnd : null;
            if (end != null && now.after(end)) throw new KeyExpiredException();
        }

        KeyInfo keyInfo(String alias) {
            return new KeyInfo(alias, false, origin, bits, start, originationEnd, consumptionEnd,
                    purposes, paddings, signaturePaddings, digests, modes, false, -1, 0,
                    false, false, false, false, false, false,
                    SECURITY_LEVEL_SOFTWARE, uses);
        }

        /**
         * The current layout: store format GKS4, with signature paddings; GKS5
         * ({@code withUses}) adds the remaining usage count.
         */
        void write(DataOutputStream out, boolean withUses) throws IOException {
            out.writeLong(id.getMostSignificantBits());
            out.writeLong(id.getLeastSignificantBits());
            out.writeInt(bits);
            out.writeInt(origin);
            out.writeInt(purposes);
            writeNames(out, modes);
            writeNames(out, paddings);
            writeNames(out, signaturePaddings);
            writeNames(out, digests);
            writeNames(out, mgf1Digests);
            out.writeBoolean(randomized);
            writeDate(out, start);
            writeDate(out, originationEnd);
            writeDate(out, consumptionEnd);
            if (withUses) out.writeInt(uses);
        }

        /**
         * {@code withSignaturePaddings}: GKS4 and GKS5; earlier formats stored symmetric keys
         * only. {@code withUses}: GKS5.
         */
        static Authorization read(DataInputStream in, boolean withSignaturePaddings, boolean withUses)
                throws IOException {
            UUID id = new UUID(in.readLong(), in.readLong());
            int bits = in.readInt(), origin = in.readInt(), purposes = in.readInt();
            String[] modes = readNames(in), paddings = readNames(in);
            String[] signatures = withSignaturePaddings ? readNames(in) : new String[0];
            String[] digests = readNames(in);
            String[] mgf1 = withSignaturePaddings ? readNames(in) : new String[0];
            boolean randomized = in.readBoolean();
            Date start = readDate(in), originationEnd = readDate(in), consumptionEnd = readDate(in);
            int uses = withUses ? in.readInt() : UNRESTRICTED_USAGE_COUNT;
            if (uses != UNRESTRICTED_USAGE_COUNT && uses <= 0) throw new IOException("Invalid usage count");
            return new Authorization(id, bits, origin, purposes, modes, paddings, signatures, digests, mgf1,
                    randomized, start, originationEnd, consumptionEnd, uses);
        }

        private static void writeNames(DataOutputStream out, String[] names) throws IOException {
            out.writeInt(names.length);
            for (String name : names) out.writeUTF(name);
        }

        private static String[] readNames(DataInputStream in) throws IOException {
            int length = in.readInt();
            if (length < 0 || length > 1024) throw new IOException("Invalid authorization size");
            String[] names = new String[length];
            for (int i = 0; i < length; i++) names[i] = in.readUTF();
            return names;
        }

        private static void writeDate(DataOutputStream out, Date date) throws IOException {
            out.writeBoolean(date != null);
            if (date != null) out.writeLong(date.getTime());
        }

        private static Date readDate(DataInputStream in) throws IOException {
            return in.readBoolean() ? new Date(in.readLong()) : null;
        }
    }

    static final class StoredKey implements SecretKey {
        private static final long serialVersionUID = 1L;
        final String alias;
        final UUID id;
        private final String algorithm;

        StoredKey(String alias, UUID id, String algorithm) {
            this.alias = alias;
            this.id = id;
            this.algorithm = algorithm;
        }

        @Override public String getAlgorithm() { return algorithm; }
        @Override public String getFormat() { return null; }
        @Override public byte[] getEncoded() { return null; }

        private void writeObject(ObjectOutputStream out) throws IOException {
            throw new NotSerializableException("AndroidKeyStore key");
        }
    }

    static boolean contains(String[] names, String wanted) {
        for (String name : names) {
            if (name.equalsIgnoreCase(wanted)) return true;
        }
        return false;
    }

    private static StoredKey storedKey(Key key, String algorithm) throws InvalidKeyException {
        if (!(key instanceof StoredKey stored) || !algorithm.equalsIgnoreCase(key.getAlgorithm())) {
            throw new InvalidKeyException("Expected an AndroidKeyStore " + algorithm + " key");
        }
        return stored;
    }

    /** A platform provider: never hand an app-supplied provider the underlying key. */
    static boolean platformCrypto(Provider provider) {
        if (provider instanceof AndroidKeyStore || provider instanceof AndroidKeyStore.CryptoOperations) {
            return false;
        }
        ClassLoader loader = provider.getClass().getClassLoader();
        if (loader == null || loader == Cipher.class.getClassLoader()) return true;
        // The runtime's own loaders above the application class path (a JDK's platform
        // loader); never an application's.
        ClassLoader system = ClassLoader.getSystemClassLoader();
        for (ClassLoader parent = system == null ? null : system.getParent(); parent != null;
                parent = parent.getParent()) {
            if (parent == loader) return true;
        }
        return false;
    }

    public static final class Factory extends SecretKeyFactorySpi {
        @Override
        protected SecretKey engineGenerateSecret(KeySpec spec) throws InvalidKeySpecException {
            throw new InvalidKeySpecException("Use KeyGenerator or KeyStore.setEntry");
        }

        @Override
        protected KeySpec engineGetKeySpec(SecretKey key, Class<?> type)
                throws InvalidKeySpecException {
            if (type != KeyInfo.class || !(key instanceof StoredKey stored)) {
                throw new InvalidKeySpecException("Expected AndroidKeyStore key and KeyInfo");
            }
            try {
                return AndroidKeyStore.resolveSecret(stored).authorization.keyInfo(stored.alias);
            } catch (InvalidKeyException e) {
                throw new InvalidKeySpecException(e);
            }
        }

        @Override
        protected SecretKey engineTranslateKey(SecretKey key) throws InvalidKeyException {
            throw new InvalidKeyException("Use KeyStore.setEntry");
        }
    }

    public abstract static class AesCipher extends CipherSpi {
        private final String mode;
        private final String padding;
        private Cipher delegate;
        private StoredKey key;
        private int purpose;
        private boolean finished;
        /** The key has a usage count: each finished operation uses it once. */
        private boolean limited;

        AesCipher(String mode, String padding) {
            this.mode = mode;
            this.padding = padding;
        }

        @Override
        protected void engineSetMode(String name) throws NoSuchAlgorithmException {
            if (!mode.equalsIgnoreCase(name)) throw new NoSuchAlgorithmException(name);
        }

        @Override
        protected void engineSetPadding(String name) throws javax.crypto.NoSuchPaddingException {
            // JCA resolves an alias to this service's own name and then sets the requested
            // padding: PKCS5Padding is JCA's name for the PKCS7 rule with AES.
            boolean pkcs7 = ENCRYPTION_PADDING_PKCS7.equals(padding) && "PKCS5Padding".equalsIgnoreCase(name);
            if (!padding.equalsIgnoreCase(name) && !pkcs7) throw new javax.crypto.NoSuchPaddingException(name);
        }

        private Cipher newCipher() throws InvalidKeyException {
            for (Provider provider : Security.getProviders()) {
                if (!platformCrypto(provider)) continue;
                try {
                    return Cipher.getInstance("AES/" + mode + "/" + padding, provider);
                } catch (NoSuchAlgorithmException | javax.crypto.NoSuchPaddingException e) {
                    if (ENCRYPTION_PADDING_PKCS7.equals(padding)) {
                        try {
                            // For AES, JCA's PKCS5Padding service applies the PKCS7 block rule.
                            return Cipher.getInstance("AES/" + mode + "/PKCS5Padding", provider);
                        } catch (NoSuchAlgorithmException | javax.crypto.NoSuchPaddingException ignored) {
                            // Try the next platform provider.
                        }
                    }
                }
            }
            throw new InvalidKeyException("No platform AES cipher for " + mode + "/" + padding);
        }

        private Key authorize(int opmode, Key key, boolean hasParams)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            delegate = null;
            this.key = storedKey(key, KEY_ALGORITHM_AES);
            int purpose;
            switch (opmode) {
                case Cipher.ENCRYPT_MODE:
                case Cipher.WRAP_MODE:
                    purpose = PURPOSE_ENCRYPT;
                    break;
                case Cipher.DECRYPT_MODE:
                case Cipher.UNWRAP_MODE:
                    purpose = PURPOSE_DECRYPT;
                    break;
                default:
                    throw new InvalidKeyException("Unsupported cipher mode");
            }
            var entry = AndroidKeyStore.resolveSecret(this.key);
            var policy = entry.authorization;
            policy.checkPurpose(purpose);
            if (!contains(policy.modes, mode) || !contains(policy.paddings, padding)) {
                throw new InvalidKeyException("Unauthorized AES block mode or padding");
            }
            if (purpose == PURPOSE_ENCRYPT && policy.randomized && hasParams) {
                throw new InvalidAlgorithmParameterException("Caller-provided IV is not permitted");
            }
            this.purpose = purpose;
            finished = false;
            limited = policy.limited();
            return entry.key;
        }

        /** The operation finished: record the use of a key with a usage count. */
        private void finish() {
            finished = true;
            if (!limited) return;
            try {
                AndroidKeyStore.consumeUse(key.alias, key.id);
            } catch (InvalidKeyException e) {
                throw new ProviderException(e);
            }
        }

        private Cipher operation() {
            if (finished) {
                if (purpose == PURPOSE_ENCRYPT && !BLOCK_MODE_ECB.equals(mode)) {
                    throw new IllegalStateException("IV already used; reinitialize the cipher");
                }
                try {
                    AndroidKeyStore.resolveSecret(key).authorization.checkPurpose(purpose);
                } catch (InvalidKeyException e) {
                    throw new ProviderException(e);
                }
                finished = false;
            }
            return delegate;
        }

        @Override
        protected void engineInit(int opmode, Key key, SecureRandom random) throws InvalidKeyException {
            try {
                engineInit(opmode, key, (AlgorithmParameterSpec) null, random);
            } catch (InvalidAlgorithmParameterException e) {
                throw new InvalidKeyException(e);
            }
        }

        @Override
        protected void engineInit(int opmode, Key key, AlgorithmParameterSpec params,
                SecureRandom random) throws InvalidKeyException, InvalidAlgorithmParameterException {
            Key raw = authorize(opmode, key, params != null);
            Cipher cipher = newCipher();
            cipher.init(opmode, raw, params, random);
            delegate = cipher;
        }

        @Override
        protected void engineInit(int opmode, Key key, AlgorithmParameters params,
                SecureRandom random) throws InvalidKeyException, InvalidAlgorithmParameterException {
            Key raw = authorize(opmode, key, params != null);
            Cipher cipher = newCipher();
            cipher.init(opmode, raw, params, random);
            delegate = cipher;
        }

        @Override protected int engineGetBlockSize() { return 16; }
        @Override protected byte[] engineGetIV() { return delegate == null ? null : delegate.getIV(); }
        @Override protected AlgorithmParameters engineGetParameters() {
            return delegate == null ? null : delegate.getParameters();
        }

        @Override protected int engineGetOutputSize(int len) { return delegate.getOutputSize(len); }

        @Override
        protected byte[] engineUpdate(byte[] input, int offset, int len) {
            return operation().update(input, offset, len);
        }

        @Override
        protected int engineUpdate(byte[] input, int offset, int len, byte[] output, int outOffset)
                throws ShortBufferException {
            return operation().update(input, offset, len, output, outOffset);
        }

        @Override
        protected int engineUpdate(ByteBuffer input, ByteBuffer output) throws ShortBufferException {
            return operation().update(input, output);
        }

        @Override
        protected void engineUpdateAAD(byte[] input, int offset, int len) {
            operation().updateAAD(input, offset, len);
        }

        @Override
        protected void engineUpdateAAD(ByteBuffer input) { operation().updateAAD(input); }

        @Override
        protected byte[] engineDoFinal(byte[] input, int offset, int len)
                throws IllegalBlockSizeException, BadPaddingException {
            Cipher cipher = operation();
            byte[] result = input == null ? cipher.doFinal() : cipher.doFinal(input, offset, len);
            finish();
            return result;
        }

        @Override
        protected int engineDoFinal(byte[] input, int offset, int len, byte[] output, int outOffset)
                throws ShortBufferException, IllegalBlockSizeException, BadPaddingException {
            Cipher cipher = operation();
            int written = input == null ? cipher.doFinal(output, outOffset)
                    : cipher.doFinal(input, offset, len, output, outOffset);
            finish();
            return written;
        }

        @Override
        protected int engineDoFinal(ByteBuffer input, ByteBuffer output)
                throws ShortBufferException, IllegalBlockSizeException, BadPaddingException {
            int written = operation().doFinal(input, output);
            finish();
            return written;
        }

        @Override
        protected byte[] engineWrap(Key key) throws IllegalBlockSizeException, InvalidKeyException {
            byte[] result = operation().wrap(key);
            finish();
            return result;
        }

        @Override
        protected Key engineUnwrap(byte[] wrapped, String algorithm, int type)
                throws InvalidKeyException, NoSuchAlgorithmException {
            Key result = operation().unwrap(wrapped, algorithm, type);
            finish();
            return result;
        }
    }

    public static final class Ecb extends AesCipher {
        public Ecb() { super(BLOCK_MODE_ECB, ENCRYPTION_PADDING_NONE); }
    }

    public static final class EcbPkcs7 extends AesCipher {
        public EcbPkcs7() { super(BLOCK_MODE_ECB, ENCRYPTION_PADDING_PKCS7); }
    }

    public static final class Cbc extends AesCipher {
        public Cbc() { super(BLOCK_MODE_CBC, ENCRYPTION_PADDING_NONE); }
    }

    public static final class CbcPkcs7 extends AesCipher {
        public CbcPkcs7() { super(BLOCK_MODE_CBC, ENCRYPTION_PADDING_PKCS7); }
    }

    public static final class Ctr extends AesCipher {
        public Ctr() { super(BLOCK_MODE_CTR, ENCRYPTION_PADDING_NONE); }
    }

    public static final class Gcm extends AesCipher {
        public Gcm() { super(BLOCK_MODE_GCM, ENCRYPTION_PADDING_NONE); }
    }

    public abstract static class Hmac extends MacSpi {
        private final String algorithm;
        private final String digest;
        private final int length;
        private Mac delegate;
        private StoredKey key;
        private boolean reset;
        private boolean limited;

        Hmac(String algorithm, String digest, int length) {
            this.algorithm = algorithm;
            this.digest = digest;
            this.length = length;
        }

        @Override
        protected void engineInit(Key key, AlgorithmParameterSpec params)
                throws InvalidKeyException, InvalidAlgorithmParameterException {
            delegate = null;
            StoredKey stored = storedKey(key, algorithm);
            var entry = AndroidKeyStore.resolveSecret(stored);
            entry.authorization.checkPurpose(PURPOSE_SIGN);
            if (!contains(entry.authorization.digests, digest)) {
                throw new InvalidKeyException("Unauthorized HMAC digest");
            }
            if (params != null) throw new InvalidAlgorithmParameterException("HMAC has no parameters");
            for (Provider provider : Security.getProviders()) {
                if (!platformCrypto(provider)) continue;
                try {
                    Mac mac = Mac.getInstance(algorithm, provider);
                    mac.init(entry.key);
                    delegate = mac;
                    this.key = stored;
                    reset = false;
                    limited = entry.authorization.limited();
                    return;
                } catch (NoSuchAlgorithmException e) {
                    // Try the next platform provider.
                }
            }
            throw new InvalidKeyException("No platform MAC for " + algorithm);
        }

        private Mac operation() {
            if (reset) {
                try {
                    AndroidKeyStore.resolveSecret(key).authorization.checkPurpose(PURPOSE_SIGN);
                } catch (InvalidKeyException e) {
                    throw new ProviderException(e);
                }
                reset = false;
            }
            return delegate;
        }

        @Override protected int engineGetMacLength() { return length; }
        @Override protected void engineUpdate(byte input) { operation().update(input); }
        @Override protected void engineUpdate(byte[] input, int offset, int len) {
            operation().update(input, offset, len);
        }
        @Override protected void engineUpdate(ByteBuffer input) { operation().update(input); }
        @Override
        protected byte[] engineDoFinal() {
            byte[] result = operation().doFinal();
            reset = true;
            if (limited) {
                try {
                    AndroidKeyStore.consumeUse(key.alias, key.id);
                } catch (InvalidKeyException e) {
                    throw new ProviderException(e);
                }
            }
            return result;
        }
        @Override
        protected void engineReset() {
            if (delegate != null) {
                delegate.reset();
                reset = true;
            }
        }
    }

    public static final class Hmac1 extends Hmac {
        public Hmac1() { super(KEY_ALGORITHM_HMAC_SHA1, DIGEST_SHA1, 20); }
    }

    public static final class Hmac224 extends Hmac {
        public Hmac224() { super(KEY_ALGORITHM_HMAC_SHA224, DIGEST_SHA224, 28); }
    }

    public static final class Hmac256 extends Hmac {
        public Hmac256() { super(KEY_ALGORITHM_HMAC_SHA256, DIGEST_SHA256, 32); }
    }

    public static final class Hmac384 extends Hmac {
        public Hmac384() { super(KEY_ALGORITHM_HMAC_SHA384, DIGEST_SHA384, 48); }
    }

    public static final class Hmac512 extends Hmac {
        public Hmac512() { super(KEY_ALGORITHM_HMAC_SHA512, DIGEST_SHA512, 64); }
    }
}
