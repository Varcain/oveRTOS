// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#[cfg(test)]
mod tests {
    use ove::{Error, ffi, net_httpd as http, net_tls, nvs};
    use std::io::{Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::time::Duration;

    unsafe extern "C" {
        fn ove_test_tls_start() -> i32;
        fn ove_test_tls_finish() -> i32;
    }

    fn port() -> u16 {
        TcpListener::bind("127.0.0.1:0")
            .unwrap()
            .local_addr()
            .unwrap()
            .port()
    }
    fn client(port: u16) -> TcpStream {
        let stream = TcpStream::connect(("127.0.0.1", port)).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        stream
    }
    unsafe extern "C" fn handler(
        _: *mut ffi::ove_httpd_req_t,
        raw: *mut ffi::ove_httpd_resp_t,
    ) -> i32 {
        // SAFETY: the server supplies a live response for this callback only.
        let response = unsafe { http::Response::from_raw(raw) };
        let result = (|| {
            if response.send(200, "text/plain\0bad", b"bad") != Err(Error::InvalidParam) {
                return Err(Error::InvalidParam);
            }
            if response.error_fmt(400, format_args!("{}", "\"".repeat(96))) != Err(Error::NoSpace) {
                return Err(Error::InvalidParam);
            }
            response.json(200, b"A\0B")
        })();
        result.map_or_else(Error::to_code, |()| 0)
    }

    #[test]
    fn move_network_owners_with_live_sockets() {
        use ove::net::{Address, NetIf, NetIfConfig, TcpStream, UdpSocket};

        let timeout = Duration::from_secs(5);
        let local = |port| Address::ipv4(127, 0, 0, 1, port);
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let datagrams = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
        datagrams.set_read_timeout(Some(timeout)).unwrap();

        let mut interface = NetIf::new().unwrap();
        interface.up(&NetIfConfig::new()).unwrap();
        let mut tcp = TcpStream::new().unwrap();
        tcp.connect(&local(listener.local_addr().unwrap().port()), timeout)
            .unwrap();
        let (mut peer, _) = listener.accept().unwrap();
        peer.set_read_timeout(Some(timeout)).unwrap();
        let mut udp = UdpSocket::new().unwrap();
        udp.bind(&local(0)).unwrap();
        let destination = local(datagrams.local_addr().unwrap().port());

        let worker = std::thread::spawn(move || {
            tcp.send_all(b"x").unwrap();
            let mut buf = [0];
            assert_eq!(tcp.recv(&mut buf, timeout).unwrap(), 1);
            assert_eq!(&buf, b"y");
            assert_eq!(udp.send_to(b"a", &destination).unwrap(), 1);
            let (len, from) = udp.recv_from(&mut buf, timeout).unwrap();
            assert_eq!(len, 1);
            assert_eq!(from.port(), destination.port());
            assert_eq!(&buf, b"b");
            interface.down();
        });
        let mut buf = [0];
        peer.read_exact(&mut buf).unwrap();
        assert_eq!(&buf, b"x");
        peer.write_all(b"y").unwrap();
        let (len, source) = datagrams.recv_from(&mut buf).unwrap();
        assert_eq!(len, 1);
        assert_eq!(&buf, b"a");
        datagrams.send_to(b"b", source).unwrap();
        worker.join().unwrap();
        assert_eq!(peer.read(&mut buf).unwrap(), 0);
    }

    #[test]
    fn http_client_response_lifetimes() {
        use ove::net_http::{Client, ClientStorage, Method};

        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let url =
            std::ffi::CString::new(format!("http://{}/", listener.local_addr().unwrap())).unwrap();
        let server = std::thread::spawn(move || {
            for (method, body) in [("GET", b"A\0B"), ("POST", b"C\0D"), ("PUT", b"E\0F")] {
                let (mut socket, _) = listener.accept().unwrap();
                socket
                    .set_read_timeout(Some(Duration::from_secs(5)))
                    .unwrap();
                let mut request = Vec::new();
                while !request.ends_with(b"\r\n\r\n") {
                    let mut byte = [0];
                    socket.read_exact(&mut byte).unwrap();
                    request.push(byte[0]);
                }
                assert!(request.starts_with(method.as_bytes()));
                socket
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n")
                    .unwrap();
                socket.write_all(body).unwrap();
            }
        });

        let make = || ove::http_client!();
        let mut client = make().unwrap();
        #[cfg(zero_heap)]
        assert!(matches!(make(), Err(Error::Busy)));
        let mut storage = ClientStorage::new();
        let mut other = Client::create(&mut storage).unwrap();
        assert_eq!(client.get(c"bad").unwrap_err(), Error::InvalidParam);
        let first = client.get(&url).unwrap();
        let second = other.post(&url, c"text/plain", b"").unwrap();
        assert_eq!(first.status(), 200);
        assert!(first.headers().ends_with(b"Content-Length: 3"));
        assert_eq!(first.body(), b"A\0B");
        let third = client
            .request_ex(Method::Put, &url, c"text/plain", b"", &[])
            .unwrap();
        assert_eq!(third.body(), b"E\0F");
        assert_eq!(second.body(), b"C\0D");
        drop(client);
        #[cfg(not(zero_heap))]
        assert_eq!(first.body(), b"A\0B");
        drop(make().unwrap());
        server.join().unwrap();
    }

    #[test]
    fn rust_response_metadata_and_binary_json() {
        assert_eq!(
            http::route("GET\0bad", "/bad", Some(handler)),
            Err(Error::InvalidParam)
        );
        assert_eq!(
            http::route("TOOLONG!", "/bad", Some(handler)),
            Err(Error::NameTooLong)
        );
        assert_eq!(
            http::route("GET", &"p".repeat(64), Some(handler)),
            Err(Error::NameTooLong)
        );
        let method = String::from("GETsuffix");
        let path = String::from("/rust-binarysuffix");
        http::route(&method[..3], &path[..12], Some(handler)).unwrap();
        drop((method, path));
        let port = port();
        http::start(port, 1024).unwrap();
        let mut socket = client(port);
        socket
            .write_all(b"GET /rust-binary HTTP/1.1\r\nHost: localhost\r\n\r\n")
            .unwrap();
        let mut response = Vec::new();
        socket.read_to_end(&mut response).unwrap();
        http::stop();
        assert!(response.starts_with(b"HTTP/1.1 200"));
        let header_end = response.windows(4).position(|s| s == b"\r\n\r\n").unwrap() + 4;
        let header = std::str::from_utf8(&response[..header_end]).unwrap();
        assert!(header.contains("Content-Type: application/json\r\nContent-Length: 3\r\n"));
        assert_eq!(&response[header_end..], b"A\0B");
    }

    #[test]
    fn rust_websocket_paths_logs_and_binary_broadcast() {
        let path = String::from("/rust-wssuffix");
        http::ws::route(&path[..8], None, None).unwrap();
        drop(path);
        assert_eq!(
            http::ws::route("/nul\0tail", None, None),
            Err(Error::InvalidParam)
        );
        let port = port();
        http::start(port, 1024).unwrap();
        let mut socket = client(port);
        socket.write_all(b"GET /rust-ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n").unwrap();
        let mut header = Vec::new();
        while !header.ends_with(b"\r\n\r\n") {
            let mut b = [0];
            socket.read_exact(&mut b).unwrap();
            header.push(b[0]);
        }
        assert!(header.starts_with(b"HTTP/1.1 101"));
        // The 101 can arrive before WS_OPEN. Wait for a pong before broadcasting.
        socket.write_all(&[0x89, 0x80, 1, 2, 3, 4]).unwrap();
        let mut pong = [0; 2];
        socket.read_exact(&mut pong).unwrap();
        assert_eq!(pong, [0x8a, 0]);
        assert_eq!(
            http::ws::broadcast("/rust-ws\0tail", b"bad"),
            Err(Error::InvalidParam)
        );
        assert_eq!(http::ws::broadcast("", b"bad"), Ok(0));
        assert_eq!(
            http::ws::broadcast(&String::from("/rust-wssuffix")[..8], b"A\0B"),
            Ok(1)
        );
        let mut frame = [0; 5];
        socket.read_exact(&mut frame).unwrap();
        assert_eq!(&frame[1..], b"\x03A\0B");
        assert_eq!(http::ws::broadcast_all(b"C\0D"), Ok(1));
        socket.read_exact(&mut frame).unwrap();
        assert_eq!(&frame[1..], b"\x03C\0D");
        let mut log = "L".repeat(2048);
        log.push('\0');
        assert_eq!(http::log_append(&log), Err(Error::InvalidParam));
        assert_eq!(http::log_append(&log[..2048]), Ok(()));
        drop(socket);
        http::stop();
    }

    #[test]
    fn file_nvs_uses_configured_prefix_limit() {
        nvs::init().unwrap();
        let max = 96 - "/tmp/ove-nvs-rust-tests".len() - 2;
        assert_eq!(nvs::key_max_len(), max);
        let prefix = format!("p{}", std::process::id());
        let key = format!("{prefix}{}", "k".repeat(max - prefix.len()));
        nvs::write_fmt(format_args!("{key}"), b"A\0B").unwrap();
        let mut bytes = [0; 2];
        assert_eq!(nvs::read(&key, &mut bytes), Ok(3));
        assert_eq!(&bytes, b"A\0");
        assert_eq!(nvs::read(&key, &mut []), Ok(3));
        assert_eq!(
            nvs::write_fmt(format_args!("{key}x"), b"bad"),
            Err(Error::InvalidParam)
        );
        assert_eq!(
            nvs::write(&(key.clone() + "\0tail"), b"bad"),
            Err(Error::InvalidParam)
        );
        let mut complete = [0; 3];
        assert_eq!(nvs::read(&key, &mut complete), Ok(3));
        assert_eq!(&complete, b"A\0B");
        nvs::erase(&key).unwrap();
        nvs::erase(&key).unwrap();
    }

    #[test]
    fn tls_hostname_is_private_terminated_and_copied() {
        fn connect<'a>(
            socket: &'a mut ove::net::TcpStream,
            cfg: &net_tls::TlsConfig<'_>,
        ) -> Result<net_tls::Session<'a>, Error> {
            ove::tls_session!(socket, cfg)
        }

        let port = unsafe { ove_test_tls_start() };
        assert!(port > 0);
        let mut socket = ove::net::TcpStream::new().unwrap();
        socket
            .connect(
                &ove::net::Address::ipv4(127, 0, 0, 1, port as u16),
                Duration::from_secs(5),
            )
            .unwrap();
        let mut ca = include_bytes!("../../net_tls/pki/ca.pem").to_vec();
        ca.push(0);
        for hostname in ["localhost\0tail".to_owned(), "h".repeat(256)] {
            let expected = if hostname.contains('\0') {
                Error::InvalidParam
            } else {
                Error::NameTooLong
            };
            assert_eq!(
                connect(
                    &mut socket,
                    &net_tls::TlsConfig {
                        ca_cert: Some(&ca),
                        hostname: Some(&hostname)
                    }
                )
                .err(),
                Some(expected)
            );
        }
        // Native fail-closed policy distinguishes valid staging from overflow,
        // without beginning a handshake or consuming the server connection.
        assert_eq!(
            connect(
                &mut socket,
                &net_tls::TlsConfig {
                    ca_cert: None,
                    hostname: Some(&"h".repeat(255)),
                }
            )
            .err(),
            Some(Error::InvalidParam)
        );
        assert_eq!(
            connect(
                &mut socket,
                &net_tls::TlsConfig {
                    ca_cert: Some(&ca),
                    hostname: None,
                }
            )
            .err(),
            Some(Error::InvalidParam)
        );
        let hostname = String::from("localhostsuffix");
        let mut session = connect(
            &mut socket,
            &net_tls::TlsConfig {
                ca_cert: Some(&ca),
                hostname: Some(&hostname[..9]),
            },
        )
        .unwrap();
        drop(hostname);
        drop(ca);
        let overwrite = [b'x'; 1024];
        std::hint::black_box(overwrite);
        assert_eq!(session.send(b"A\0B").unwrap(), 3);
        let mut bytes = [0; 3];
        let mut n = 0;
        while n < 3 {
            let got = session.recv(&mut bytes[n..]).unwrap();
            assert!(got > 0);
            n += got;
        }
        assert_eq!(&bytes, b"B\0A");
        session.close();
        drop(socket);
        assert_eq!(unsafe { ove_test_tls_finish() }, 0);
    }
}
