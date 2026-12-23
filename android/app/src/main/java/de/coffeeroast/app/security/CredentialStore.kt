package de.coffeeroast.app.security

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import de.coffeeroast.app.model.DeviceCredentials
import org.json.JSONObject
import java.security.KeyStore
import java.util.UUID
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

class CredentialStore(context: Context) {
    private val preferences = context.getSharedPreferences("coffeeroast_credentials", Context.MODE_PRIVATE)
    private val keyStore = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }

    @Synchronized fun save(deviceId: String, credentials: DeviceCredentials) {
        require(deviceId.matches(Regex("[A-Za-z0-9._-]{1,64}")))
        val cipher = Cipher.getInstance(TRANSFORMATION).apply {
            init(Cipher.ENCRYPT_MODE, key())
            updateAAD(deviceId.toByteArray(Charsets.US_ASCII))
        }
        val plaintext = JSONObject().put("clientId", credentials.clientId).put("token", credentials.token).toString().toByteArray()
        val encrypted = cipher.doFinal(plaintext)
        plaintext.fill(0)
        check(preferences.edit().putString("$deviceId.iv", Base64.encodeToString(cipher.iv, Base64.NO_WRAP)).putString("$deviceId.data", Base64.encodeToString(encrypted, Base64.NO_WRAP)).commit())
        encrypted.fill(0)
    }

    @Synchronized fun load(deviceId: String): DeviceCredentials? = runCatching {
        val iv = Base64.decode(preferences.getString("$deviceId.iv", null) ?: return null, Base64.NO_WRAP)
        val data = Base64.decode(preferences.getString("$deviceId.data", null) ?: return null, Base64.NO_WRAP)
        val cipher = Cipher.getInstance(TRANSFORMATION).apply {
            init(Cipher.DECRYPT_MODE, key(), GCMParameterSpec(128, iv))
            updateAAD(deviceId.toByteArray(Charsets.US_ASCII))
        }
        val plaintext = cipher.doFinal(data)
        val json = JSONObject(String(plaintext))
        val result = DeviceCredentials(json.getString("clientId"), json.getString("token"))
        plaintext.fill(0); data.fill(0); iv.fill(0)
        require(result.clientId.matches(Regex("[A-Za-z0-9._-]{1,32}")) && result.token.matches(Regex("[0-9a-f]{64}")))
        result
    }.getOrNull()

    @Synchronized fun remove(deviceId: String) {
        check(preferences.edit().remove("$deviceId.iv").remove("$deviceId.data").commit())
    }

    @Synchronized fun stableClientId(): String {
        preferences.getString(CLIENT_ID_KEY, null)?.let { existing ->
            if (existing.matches(Regex("android-[0-9a-f]{24}"))) return existing
        }
        val generated = "android-" + UUID.randomUUID().toString().replace("-", "").take(24)
        check(preferences.edit().putString(CLIENT_ID_KEY, generated).commit())
        return generated
    }

    private fun key(): SecretKey = (keyStore.getKey(KEY_ALIAS, null) as? SecretKey) ?: KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore").run {
        init(KeyGenParameterSpec.Builder(KEY_ALIAS, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT).setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE).setKeySize(256).build()); generateKey()
    }
    companion object {
        private const val KEY_ALIAS = "coffeeroast-device-credentials-v1"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
        private const val CLIENT_ID_KEY = "stableClientId"
    }
}
