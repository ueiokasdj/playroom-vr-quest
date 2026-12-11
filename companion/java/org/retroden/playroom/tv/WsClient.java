// SPDX-License-Identifier: GPL-2.0-or-later
package org.retroden.playroom.tv;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;

/** Just enough WebSocket (RFC 6455) to talk to PlayRoom VR Host's TV server. */
final class WsClient {
    interface Listener {
        void onBinary(byte[] data);
        void onText(String text);
        void onClosed(String why);
    }

    private final Socket socket = new Socket();
    private OutputStream out;
    private volatile boolean open;
    private final SecureRandom random = new SecureRandom();

    /** Connects and runs the reading loop on a thread of its own. */
    void connect(String host, int port, Listener listener) {
        Thread thread = new Thread(() -> {
            String why = "closed";
            try {
                socket.setTcpNoDelay(true);
                socket.connect(new InetSocketAddress(host, port), 4000);
                socket.setSoTimeout(0);
                InputStream raw = new BufferedInputStream(socket.getInputStream(), 1 << 16);
                out = socket.getOutputStream();
                byte[] keyBytes = new byte[16];
                random.nextBytes(keyBytes);
                String key = android.util.Base64.encodeToString(keyBytes, android.util.Base64.NO_WRAP);
                String request = "GET /ws HTTP/1.1\r\nHost: " + host + ":" + port
                        + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "
                        + key + "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: PlayRoomVRTV\r\n\r\n";
                synchronized (this) {
                    out.write(request.getBytes(StandardCharsets.US_ASCII));
                    out.flush();
                }
                String status = readHeaders(raw);
                if (!status.contains(" 101")) {
                    throw new IOException("the headset said " + status);
                }
                open = true;
                readLoop(new DataInputStream(raw), listener);
            } catch (IOException e) {
                why = e.getMessage() != null ? e.getMessage() : e.toString();
            } finally {
                open = false;
                close();
                listener.onClosed(why);
            }
        }, "tv-socket");
        thread.start();
    }

    boolean isOpen() {
        return open;
    }

    private static String readHeaders(InputStream in) throws IOException {
        ByteArrayOutputStream header = new ByteArrayOutputStream();
        int last = 0;
        while (last != 0x0d0a0d0a) {
            int b = in.read();
            if (b < 0) {
                throw new IOException("connection closed");
            }
            header.write(b);
            last = (last << 8) | b;
            if (header.size() > 16384) {
                throw new IOException("bad answer");
            }
        }
        String text = new String(header.toByteArray(), StandardCharsets.US_ASCII);
        int end = text.indexOf("\r\n");
        return end > 0 ? text.substring(0, end) : text;
    }

    private void readLoop(DataInputStream in, Listener listener) throws IOException {
        ByteArrayOutputStream message = new ByteArrayOutputStream();
        int messageOpcode = 0;
        while (open) {
            int b0 = in.readUnsignedByte();
            int b1 = in.readUnsignedByte();
            boolean fin = (b0 & 0x80) != 0;
            int opcode = b0 & 0x0f;
            long length = b1 & 0x7f;
            if (length == 126) {
                length = in.readUnsignedShort();
            } else if (length == 127) {
                length = in.readLong();
            }
            if (length > 64L << 20) {
                throw new IOException("frame too large");
            }
            byte[] mask = null;
            if ((b1 & 0x80) != 0) {
                mask = new byte[4];
                in.readFully(mask);
            }
            byte[] payload = new byte[(int) length];
            in.readFully(payload);
            if (mask != null) {
                for (int i = 0; i < payload.length; i++) {
                    payload[i] ^= mask[i & 3];
                }
            }
            if (opcode == 0x8) {
                return;
            } else if (opcode == 0x9) {
                send(0xA, payload);
                continue;
            } else if (opcode == 0xA) {
                continue;
            }
            if (opcode != 0) {
                messageOpcode = opcode;
                message.reset();
            }
            message.write(payload);
            if (!fin) {
                continue;
            }
            byte[] data = message.toByteArray();
            message.reset();
            if (messageOpcode == 0x1) {
                listener.onText(new String(data, StandardCharsets.UTF_8));
            } else if (messageOpcode == 0x2) {
                listener.onBinary(data);
            }
        }
    }

    void sendBinary(byte[] data) {
        send(0x2, data);
    }

    private void send(int opcode, byte[] data) {
        if (!open) {
            return;
        }
        byte[] mask = new byte[4];
        random.nextBytes(mask);
        int header = data.length < 126 ? 2 : data.length < 65536 ? 4 : 10;
        byte[] frame = new byte[header + 4 + data.length];
        frame[0] = (byte) (0x80 | opcode);
        if (header == 2) {
            frame[1] = (byte) (0x80 | data.length);
        } else if (header == 4) {
            frame[1] = (byte) (0x80 | 126);
            frame[2] = (byte) (data.length >> 8);
            frame[3] = (byte) data.length;
        } else {
            frame[1] = (byte) (0x80 | 127);
            for (int i = 0; i < 8; i++) {
                frame[2 + i] = (byte) ((long) data.length >> (56 - 8 * i));
            }
        }
        System.arraycopy(mask, 0, frame, header, 4);
        for (int i = 0; i < data.length; i++) {
            frame[header + 4 + i] = (byte) (data[i] ^ mask[i & 3]);
        }
        try {
            synchronized (this) {
                out.write(frame);
                out.flush();
            }
        } catch (IOException e) {
            close();
        }
    }

    void close() {
        open = false;
        try {
            socket.close();
        } catch (IOException e) {
            // Gone already.
        }
    }
}
