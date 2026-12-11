// SPDX-License-Identifier: GPL-2.0-or-later
package com.astrobotquest.vrhost;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.math.BigInteger;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.file.Files;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.SecureRandom;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.security.spec.PKCS8EncodedKeySpec;
import java.io.ByteArrayInputStream;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLServerSocket;
import javax.net.ssl.SSLSocket;

/**
 * TV mode over HTTPS, for TV browsers that only open https:// addresses (Samsung's, LG's): a TLS
 * port in front of the plain one the native side serves, the page and its WebSocket alike. The
 * certificate is the headset's own, made on first start and kept, so that a browser told once
 * to go on anyway keeps going on.
 */
public final class TlsProxy {
    public interface Log {
        void info(String text);
    }

    private final int port;
    private final int target;
    private final File folder;
    private final Log log;
    private volatile ServerSocket server;

    public TlsProxy(int port, int target, File folder, Log log) {
        this.port = port;
        this.target = target;
        this.folder = folder;
        this.log = log;
    }

    public void start() {
        Thread thread = new Thread(this::run, "tv-https");
        thread.setDaemon(true);
        thread.start();
    }

    public void stop() {
        ServerSocket current = server;
        server = null;
        if (current != null) {
            try {
                current.close();
            } catch (IOException ignored) {
            }
        }
    }

    private void run() {
        try {
            SSLContext context = context();
            SSLServerSocket socket =
                    (SSLServerSocket) context.getServerSocketFactory().createServerSocket();
            socket.setReuseAddress(true);
            socket.bind(new InetSocketAddress(port));
            server = socket;
            log.info("TV mode over HTTPS on port " + port);
            while (server != null) {
                Socket client = socket.accept();
                Thread connection = new Thread(() -> serve((SSLSocket) client), "tv-https-conn");
                connection.setDaemon(true);
                connection.start();
            }
        } catch (Exception e) {
            if (server != null) {
                log.info("TV mode over HTTPS stopped: " + e);
            }
        }
    }

    private void serve(SSLSocket client) {
        try (SSLSocket tls = client; Socket plain = new Socket()) {
            tls.setTcpNoDelay(true);
            tls.setSoTimeout(0);
            tls.startHandshake();
            plain.setTcpNoDelay(true);
            plain.connect(new InetSocketAddress("127.0.0.1", target), 3000);
            Thread up = new Thread(() -> pump(tls, plain), "tv-https-up");
            up.setDaemon(true);
            up.start();
            pump(plain, tls);
            up.join(2000);
        } catch (Exception e) {
            // A browser that turned the certificate down, or went away.
        }
    }

    private static void pump(Socket from, Socket to) {
        byte[] buffer = new byte[64 * 1024];
        try {
            InputStream in = from.getInputStream();
            OutputStream out = to.getOutputStream();
            for (int count; (count = in.read(buffer)) > 0; ) {
                out.write(buffer, 0, count);
                out.flush();
            }
        } catch (IOException ignored) {
        }
        try {
            from.close();
        } catch (IOException ignored) {
        }
        try {
            to.close();
        } catch (IOException ignored) {
        }
    }

    // --- the certificate --------------------------------------------------------------------

    private SSLContext context() throws Exception {
        File keyFile = new File(folder, "tv-tls.key");
        File certFile = new File(folder, "tv-tls.crt");
        PrivateKey key = null;
        X509Certificate cert = null;
        if (keyFile.isFile() && certFile.isFile()) {
            try {
                key = KeyFactory.getInstance("RSA").generatePrivate(
                        new PKCS8EncodedKeySpec(Files.readAllBytes(keyFile.toPath())));
                cert = (X509Certificate) CertificateFactory.getInstance("X.509")
                        .generateCertificate(new ByteArrayInputStream(
                                Files.readAllBytes(certFile.toPath())));
            } catch (Exception e) {
                key = null;
                cert = null;
            }
        }
        if (key == null || cert == null) {
            KeyPairGenerator generator = KeyPairGenerator.getInstance("RSA");
            generator.initialize(2048, new SecureRandom());
            KeyPair pair = generator.generateKeyPair();
            byte[] der = selfSigned(pair, "PlayRoom VR TV");
            key = pair.getPrivate();
            cert = (X509Certificate) CertificateFactory.getInstance("X.509")
                    .generateCertificate(new ByteArrayInputStream(der));
            folder.mkdirs();
            Files.write(keyFile.toPath(), key.getEncoded());
            Files.write(certFile.toPath(), der);
            log.info("TV mode: made the headset's HTTPS certificate");
        }
        KeyStore store = KeyStore.getInstance(KeyStore.getDefaultType());
        store.load(null, null);
        char[] password = "playroom".toCharArray();
        store.setKeyEntry("tv", key, password, new Certificate[] {cert});
        KeyManagerFactory managers =
                KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
        managers.init(store, password);
        SSLContext context = SSLContext.getInstance("TLS");
        context.init(managers.getKeyManagers(), null, null);
        return context;
    }

    /** A self-signed X.509 v3 certificate (SHA256withRSA) for the key pair, valid 2025-2045. */
    static byte[] selfSigned(KeyPair pair, String commonName) throws Exception {
        byte[] sha256WithRsa = oid(1, 2, 840, 113549, 1, 1, 11);
        byte[] algorithm = seq(sha256WithRsa, tlv(0x05, new byte[0]));
        byte[] name = seq(set(seq(oid(2, 5, 4, 3), tlv(0x0c, commonName.getBytes("UTF-8")))));
        byte[] validity = seq(tlv(0x17, "250101000000Z".getBytes("US-ASCII")),
                tlv(0x18, "20450101000000Z".getBytes("US-ASCII")));
        PublicKey publicKey = pair.getPublic();
        byte[] serial = new BigInteger(63, new SecureRandom()).add(BigInteger.ONE).toByteArray();
        // Extensions: basic constraints (not a CA) and key usage (digital signature, key
        // encipherment), and server authentication.
        byte[] basic = seq(oid(2, 5, 29, 19), tlv(0x04, seq()));
        byte[] usage = seq(oid(2, 5, 29, 15), tlv(0x01, new byte[] {(byte) 0xff}),
                tlv(0x04, tlv(0x03, new byte[] {5, (byte) 0xa0})));
        byte[] extended = seq(oid(2, 5, 29, 37), tlv(0x04, seq(oid(1, 3, 6, 1, 5, 5, 7, 3, 1))));
        byte[] extensions = tlv(0xa3, seq(basic, usage, extended));
        byte[] tbs = seq(tlv(0xa0, tlv(0x02, new byte[] {2})), tlv(0x02, serial), algorithm, name,
                validity, name, publicKey.getEncoded(), extensions);
        Signature signature = Signature.getInstance("SHA256withRSA");
        signature.initSign(pair.getPrivate());
        signature.update(tbs);
        byte[] signed = signature.sign();
        byte[] bits = new byte[signed.length + 1];
        System.arraycopy(signed, 0, bits, 1, signed.length);
        return seq(tbs, algorithm, tlv(0x03, bits));
    }

    private static byte[] tlv(int tag, byte[] value) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(tag);
        int length = value.length;
        if (length < 0x80) {
            out.write(length);
        } else if (length < 0x100) {
            out.write(0x81);
            out.write(length);
        } else if (length < 0x10000) {
            out.write(0x82);
            out.write(length >> 8);
            out.write(length);
        } else {
            out.write(0x83);
            out.write(length >> 16);
            out.write(length >> 8);
            out.write(length);
        }
        out.write(value, 0, value.length);
        return out.toByteArray();
    }

    private static byte[] seq(byte[]... parts) {
        return tlv(0x30, concat(parts));
    }

    private static byte[] set(byte[]... parts) {
        return tlv(0x31, concat(parts));
    }

    private static byte[] concat(byte[]... parts) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (byte[] part : parts) {
            out.write(part, 0, part.length);
        }
        return out.toByteArray();
    }

    private static byte[] oid(long... arcs) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write((int) (arcs[0] * 40 + arcs[1]));
        for (int i = 2; i < arcs.length; i++) {
            long arc = arcs[i];
            int groups = 1;
            for (long rest = arc >> 7; rest > 0; rest >>= 7) {
                groups++;
            }
            for (int g = groups - 1; g >= 0; g--) {
                int bits = (int) ((arc >> (7 * g)) & 0x7f);
                out.write(g > 0 ? bits | 0x80 : bits);
            }
        }
        return tlv(0x06, out.toByteArray());
    }
}
