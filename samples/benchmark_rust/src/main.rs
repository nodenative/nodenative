// The same answer as /plain from webserver.cpp, from the fastest Rust servers, as a reference for benchmark.sh:
// HTTP/1.1 on port 8082, HTTP/2 (and HTTP/1.1) with TLS on port 8445.
// usage: benchmark_rust hyper|actix THREADS CERT_FILE KEY_FILE
//  hyper: tokio runtime, single threaded for 1 thread, otherwise its multi threaded runtime with work stealing
//  actix: one single threaded runtime for each worker, like http::Cluster (and one more thread that accepts)
use std::{convert::Infallible, env, process, sync::Arc};

use bytes::Bytes;
use http_body_util::Full;
use hyper::{Request, Response, body::Incoming, service::service_fn};
use hyper_util::rt::{TokioExecutor, TokioIo};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, pem::PemObject};
use tokio::net::TcpListener;
use tokio_rustls::TlsAcceptor;

const BODY: &[u8] = b"C++ FTW\n";

fn tls_config(cert: &str, key: &str) -> rustls::ServerConfig {
    let certs = CertificateDer::pem_file_iter(cert)
        .and_then(|certs| certs.collect::<Result<Vec<_>, _>>())
        .expect("certificate");
    let key = PrivateKeyDer::from_pem_file(key).expect("key");
    // aws-lc-rs, the default of rustls. Both it and ring are compiled in, so it must be named.
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let mut config = rustls::ServerConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .expect("TLS versions")
        .with_no_client_auth()
        .with_single_cert(certs, key)
        .expect("TLS configuration");
    config.alpn_protocols = vec![b"h2".to_vec(), b"http/1.1".to_vec()];
    config
}

async fn plain(_: Request<Incoming>) -> Result<Response<Full<Bytes>>, Infallible> {
    Ok(Response::new(Full::new(Bytes::from_static(BODY))))
}

async fn run_hyper(config: rustls::ServerConfig) {
    let http = TcpListener::bind("127.0.0.1:8082")
        .await
        .expect("bind 8082");
    let https = TcpListener::bind("127.0.0.1:8445")
        .await
        .expect("bind 8445");
    let acceptor = TlsAcceptor::from(Arc::new(config));
    tokio::spawn(async move {
        loop {
            let Ok((socket, _)) = http.accept().await else {
                continue;
            };
            let _ = socket.set_nodelay(true);
            tokio::spawn(async move {
                let _ = hyper::server::conn::http1::Builder::new()
                    .serve_connection(TokioIo::new(socket), service_fn(plain))
                    .await;
            });
        }
    });
    loop {
        let Ok((socket, _)) = https.accept().await else {
            continue;
        };
        let _ = socket.set_nodelay(true);
        let acceptor = acceptor.clone();
        tokio::spawn(async move {
            let Ok(stream) = acceptor.accept(socket).await else {
                return;
            };
            // HTTP/1.1 or HTTP/2, as ALPN chose
            let _ = hyper_util::server::conn::auto::Builder::new(TokioExecutor::new())
                .serve_connection(TokioIo::new(stream), service_fn(plain))
                .await;
        });
    }
}

fn run_actix(threads: usize, config: rustls::ServerConfig) -> std::io::Result<()> {
    use actix_web::{App, HttpResponse, HttpServer, web};
    actix_web::rt::System::new().block_on(async move {
        HttpServer::new(|| {
            App::new().route(
                "/plain",
                web::get().to(|| async { HttpResponse::Ok().body(BODY) }),
            )
        })
        .workers(threads)
        .bind(("127.0.0.1", 8082))?
        .bind_rustls_0_23(("127.0.0.1", 8445), config)?
        .run()
        .await
    })
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() != 5 {
        eprintln!("usage: {} hyper|actix THREADS CERT_FILE KEY_FILE", args[0]);
        process::exit(2);
    }
    let threads: usize = args[2].parse().expect("THREADS");
    let config = tls_config(&args[3], &args[4]);
    match args[1].as_str() {
        "hyper" => {
            let mut builder = if threads == 1 {
                tokio::runtime::Builder::new_current_thread()
            } else {
                let mut builder = tokio::runtime::Builder::new_multi_thread();
                builder.worker_threads(threads);
                builder
            };
            builder
                .enable_all()
                .build()
                .expect("runtime")
                .block_on(run_hyper(config));
        }
        "actix" => run_actix(threads, config).expect("actix"),
        other => {
            eprintln!("unknown server {other}");
            process::exit(2);
        }
    }
}
