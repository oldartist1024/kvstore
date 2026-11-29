// Node.js TCP 客户端示例：连接成功后发送 GET 命令，收到 data 事件时打印响应并关闭连接。
// data 事件表示收到一段字节数据，不保证天然对应一条完整业务消息。

const net = require('net');

const client = net.createConnection({ port: 2000, host: '192.168.243.131' }, () => {
  console.log('connect kvstore');

  client.write('GET Teacher\r\n');
});

client.on('data', (data) => {
  console.log(`recv：${data.toString()}`);

  client.end();
});

client.on('error', (err) => {
  console.error('connect failed：', err);
});

client.on('close', () => {
  console.log('close connection');
});



