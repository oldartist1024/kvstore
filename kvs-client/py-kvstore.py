# Python TCP 客户端示例：连接服务端，发送 GET 命令，接收一次响应并打印。
# TCP 是字节流；生产级客户端应自行定义消息边界并循环收发。

import socket

def main():
    client_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)

    server_address = ('192.168.243.131', 2000)  

    try:
        client_socket.connect(server_address)

        message = "GET Teacher\r\n"
        client_socket.sendall(message.encode())

        response = client_socket.recv(1024)
        
        print("recv:", response.decode())
    
    except Exception as e:
        print("发生异常:", str(e))
    
    finally:
        client_socket.close()

if __name__ == '__main__':
    main()


