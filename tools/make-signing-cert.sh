#!/bin/sh
# Creates a self-signed code-signing certificate, "G4Bridge Local Signing", in the login
# keychain, used only to sign this project's G4Bridge.app. It gives the app a stable
# identity, so macOS keeps its Local Network approval across rebuilds. Only codesign may
# use the private key. Remove it with Keychain Access, or:
#   security delete-identity -c "G4Bridge Local Signing"
set -e
NAME="G4Bridge Local Signing"
if security find-certificate -c "$NAME" >/dev/null 2>&1; then echo "already exists"; exit 0; fi
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT; umask 077; cd "$D"
cat > cfg.cnf <<CNF
[req]
distinguished_name = dn
x509_extensions = ext
prompt = no
[dn]
CN = $NAME
[ext]
basicConstraints = critical, CA:false
keyUsage = critical, digitalSignature
extendedKeyUsage = critical, codeSigning
subjectKeyIdentifier = hash
CNF
/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem -days 3650 -config cfg.cnf 2>/dev/null
PASS=$(/usr/bin/openssl rand -hex 16)
/usr/bin/openssl pkcs12 -export -inkey key.pem -in cert.pem -out id.p12 -passout pass:"$PASS" -name "$NAME" 2>/dev/null
security import id.p12 -k ~/Library/Keychains/login.keychain-db -P "$PASS" -T /usr/bin/codesign
rm -P key.pem id.p12 2>/dev/null || true
echo "created \"$NAME\" (self-signed; macOS will list it as not trusted, which codesign accepts)"
