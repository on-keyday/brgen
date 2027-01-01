#!/bin/sh
# Generates X509.java, compiles, and runs all of the tests. Needs a JDK (21 or later), openssl, and ebmgen and
# ebm2java in rebrgen/tool (or in EBM_TOOL_DIR).
set -eu
cd "$(dirname "$0")"
sh build.sh
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
javac -Xlint:all,-serial,-cast -Werror -cp out -d "$work/classes" test/*.java

# certificates of two other programs, with the kinds of key and the extensions that Java can read
key() { # alias, then the options of the key and the certificate
    name=$1; shift
    keytool -J-XX:TieredStopAtLevel=1 -genkeypair -alias "$name" -keystore "$work/keytool.p12" -storepass changeit "$@" 2>"$work/log" || { cat "$work/log"; exit 1; }
}
key root -keyalg RSA -keysize 2048 -dname "CN=root, O=Example, C=JP" -ext bc:c=ca:true,pathlen:3 -validity 3650
key middle -keyalg EC -groupname secp384r1 -dname "CN=middle, OU=a+OU=b, O=\"Example, Inc.\"" -signer root -ext bc:c=ca:true,pathlen:0 -ext ku:c=keyCertSign,cRLSign
key leaf -keyalg EC -groupname secp256r1 -dname "CN=leaf.example" -signer middle \
    -ext san=dns:leaf.example,dns:www.example,ip:10.0.0.1,ip:2001:db8::1,email:a@example.com,uri:http://a.example/x,oid:1.2.3.4 \
    -ext ku:c=digitalSignature,keyAgreement,decipherOnly -ext eku=serverAuth,clientAuth,1.2.3.4 \
    -ext aia=caIssuers:uri:http://a.example/ca.der,ocsp:uri:http://a.example/ocsp -ext crl=uri:http://a.example/crl -ext 1.2.3.5=04:02:00:01
key pss -keyalg RSASSA-PSS -keysize 2048 -dname "CN=pss"
key dsa -keyalg DSA -keysize 2048 -dname "CN=dsa"
key ed25519 -keyalg Ed25519 -dname "CN=ed25519, DC=a, DC=example"
key ed448 -keyalg Ed448 -dname "CN=ed448" -ext ian=dns:issuer.example
for curve in prime256v1 secp521r1; do
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:$curve -nodes -keyout /dev/null -days 30 -subj "/CN=$curve/emailAddress=a@example.com" \
        -addext "certificatePolicies=1.2.3.4,2.5.29.32.0" -addext "nameConstraints=permitted;DNS:example" \
        -addext "subjectAltName=dirName:dir" -config openssl.cnf 2>"$work/log" >>"$work/openssl.pem" || { cat "$work/log"; exit 1; }
done
java -cp "out:$work/classes" Tests "$work"
