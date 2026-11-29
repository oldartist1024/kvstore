// Rust TCP 客户端示例：使用 TcpStream 连接服务端，发送 GET 命令并读取一次响应。
// read() 返回的是本次读到的字节数，不代表一条协议消息必然完整。

use std::io::{self, Read, Write};
use std::net::TcpStream;

fn main() -> io::Result<()> {
    let server_address = "192.168.243.131:2000";

    let mut stream = TcpStream::connect(server_address)?;

    stream.write_all(b"GET Teacher\r\n")?;

    let mut buffer = [0; 1024];
    let bytes_read = stream.read(&mut buffer)?;
    println!("Received: {}", String::from_utf8_lossy(&buffer[..bytes_read]));

    Ok(())
}
