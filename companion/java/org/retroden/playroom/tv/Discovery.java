// SPDX-License-Identifier: GPL-2.0-or-later
package org.retroden.playroom.tv;

import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;

/**
 * Finds PlayRoom VR Host on the local network: it says "PLAYROOMVR/1 <port> <name>" to
 * everyone on UDP port 47913 every second, and answers "PLAYROOMVR/1 ?" straight away.
 */
final class Discovery {
    static final int PORT = 47913;

    interface Listener {
        void onFound(String address, int port, String name);
    }

    private volatile boolean running;
    private DatagramSocket socket;

    void start(Listener listener) {
        running = true;
        Thread thread = new Thread(() -> {
            try {
                socket = new DatagramSocket(null);
                socket.setReuseAddress(true);
                socket.setBroadcast(true);
                socket.bind(new InetSocketAddress(PORT));
                socket.setSoTimeout(500);
            } catch (Exception e) {
                // The port may be taken: asking still works, from any port.
                try {
                    socket = new DatagramSocket();
                    socket.setBroadcast(true);
                    socket.setSoTimeout(500);
                } catch (Exception again) {
                    return;
                }
            }
            byte[] query = "PLAYROOMVR/1 ?".getBytes(StandardCharsets.US_ASCII);
            long nextQuery = 0;
            byte[] buffer = new byte[512];
            while (running) {
                long now = System.currentTimeMillis();
                if (now >= nextQuery) {
                    nextQuery = now + 2000;
                    try {
                        socket.send(new DatagramPacket(query, query.length,
                                InetAddress.getByName("255.255.255.255"), PORT));
                    } catch (Exception e) {
                        // No network yet.
                    }
                }
                try {
                    DatagramPacket packet = new DatagramPacket(buffer, buffer.length);
                    socket.receive(packet);
                    String text = new String(packet.getData(), 0, packet.getLength(),
                            StandardCharsets.UTF_8);
                    if (!text.startsWith("PLAYROOMVR/1 ") || text.startsWith("PLAYROOMVR/1 ?")) {
                        continue;
                    }
                    String[] parts = text.substring(13).split(" ", 2);
                    int port = Integer.parseInt(parts[0].trim());
                    String name = parts.length > 1 ? parts[1].trim() : "Quest";
                    listener.onFound(packet.getAddress().getHostAddress(), port, name);
                } catch (SocketTimeoutException e) {
                    // Ask again.
                } catch (Exception e) {
                    if (!running) {
                        break;
                    }
                }
            }
            socket.close();
        }, "tv-discovery");
        thread.start();
    }

    void stop() {
        running = false;
        DatagramSocket current = socket;
        if (current != null) {
            current.close();
        }
    }
}
