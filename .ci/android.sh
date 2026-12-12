#!/bin/bash -ex

export NDK_CCACHE=$(which ccache)

if [ ! -z "${ANDROID_KEYSTORE_B64}" ]; then
    export ANDROID_KEYSTORE_FILE="${GITHUB_WORKSPACE}/ks.jks"
    decoded="${GITHUB_WORKSPACE}/ks-decoded"
    base64 --decode <<< "${ANDROID_KEYSTORE_B64}" > "${decoded}"
    # The secret may hold either a JKS or a PKCS#12 keystore; Gradle is always handed a JKS. The
    # alias inside a PKCS#12 file is not the keytool alias, so after the conversion the entry is
    # renamed to the alias the app is configured with. The trace is turned off here so that the
    # password does not end up in the published build log.
    keytool="${JAVA_HOME:+${JAVA_HOME}/bin/}keytool"
    set +x
    rm -f "${ANDROID_KEYSTORE_FILE}"
    if "${keytool}" -importkeystore -noprompt \
            -srckeystore "${decoded}" -srcstoretype PKCS12 \
            -srcstorepass "${ANDROID_KEYSTORE_PASS}" \
            -destkeystore "${ANDROID_KEYSTORE_FILE}" -deststoretype JKS \
            -deststorepass "${ANDROID_KEYSTORE_PASS}"; then
        found="$("${keytool}" -list -keystore "${ANDROID_KEYSTORE_FILE}" \
            -storepass "${ANDROID_KEYSTORE_PASS}" |
            awk -F',' '/PrivateKeyEntry/ {print $1}' | head -n 1 | xargs)"
        if [ -n "${found}" ] && [ "${found}" != "${ANDROID_KEY_ALIAS}" ]; then
            echo "Renaming the keystore entry '${found}' to '${ANDROID_KEY_ALIAS}'"
            "${keytool}" -changealias -keystore "${ANDROID_KEYSTORE_FILE}" \
                -storepass "${ANDROID_KEYSTORE_PASS}" \
                -alias "${found}" -destalias "${ANDROID_KEY_ALIAS}"
        fi
    else
        echo "The keystore is not PKCS#12, using it as it is"
        cp "${decoded}" "${ANDROID_KEYSTORE_FILE}"
    fi
    echo "Entries in the keystore:"
    "${keytool}" -list -keystore "${ANDROID_KEYSTORE_FILE}" \
        -storepass "${ANDROID_KEYSTORE_PASS}" | grep -E 'Entry,' || true
    set -x
    rm -f "${decoded}"
fi

cd src/android
chmod +x ./gradlew

if [[ "$TARGET" == "googleplay" ]]; then
    ./gradlew assembleGooglePlayRelease
    ./gradlew bundleGooglePlayRelease
else
    # rfplus has an application id of its own, so it installs next to Azahar RF; that is the build
    # people install, and building the vanilla flavor as well would double the native build. Set
    # CI_BUILD_VANILLA=1 to get it too.
    if [[ "${CI_BUILD_VANILLA:-0}" == "1" ]]; then
        ./gradlew assembleVanillaRelease
    fi
    ./gradlew assembleRfplusRelease
fi

ccache -s -v

if [ ! -z "${ANDROID_KEYSTORE_B64}" ]; then
    rm "${ANDROID_KEYSTORE_FILE}"
fi
