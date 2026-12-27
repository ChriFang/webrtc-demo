/*
 * 浏览器端 ICE 配置：STUN + TURN（同名 relay 服务，默认端口 3478）。
 *
 * 默认假设 turnserver 和页面跑在同一台机器上，所以 TURN 地址取 location.hostname。
 * 这是 demo 的默认值；生产环境请换成通过信令下发的临时凭证，不要在前端硬编码密码。
 *
 * 可用查询参数覆盖：
 *   ?turn=0                         关闭 TURN
 *   ?turnHost=192.168.1.10          TURN 主机
 *   ?turnPort=3478                  TURN 端口
 *   ?turnUser=webrtc                TURN 用户名
 *   ?turnPassword=webrtc-turn-demo  TURN 密码
 *   ?stun=stun:stun.l.google.com:19302  STUN（传空字符串可关闭）
 *   ?relay=1                        强制只使用 relay 候选（iceTransportPolicy: 'relay'）
 */
(function () {
  const params = new URLSearchParams(window.location.search);

  const turnEnabled = params.get('turn') !== '0';
  const pageHost = window.location.hostname || '';
  const turnHost = params.get('turnHost') || pageHost || '127.0.0.1';
  const turnPort = params.get('turnPort') || '3478';
  const turnUser = params.get('turnUser') || 'webrtc';
  const turnPassword = params.get('turnPassword') || 'webrtc-turn-demo';
  const stunUrl = params.has('stun') ? params.get('stun') : 'stun:stun.l.google.com:19302';
  const isLoopbackHost = (host) => {
    const h = String(host).replace(/^\[|\]$/g, '').toLowerCase();
    return h === 'localhost' || h === '::1' || h === '0:0:0:0:0:0:0:1' || /^127\./.test(h);
  };

  const iceServers = [];
  if (stunUrl) {
    iceServers.push({ urls: stunUrl });
  }
  if (turnEnabled) {
    const host = turnHost.includes(':') && !turnHost.startsWith('[')
      ? `[${turnHost}]`
      : turnHost;
    iceServers.push({
      urls: `turn:${host}:${turnPort}?transport=udp`,
      username: turnUser,
      credential: turnPassword,
    });
  }

  window.WEBRTC_ICE_CONFIG = {
    iceServers,
    iceTransportPolicy: params.get('relay') === '1' ? 'relay' : 'all',
  };
  window.WEBRTC_TURN_ENABLED = turnEnabled;
  window.WEBRTC_ICE_WARNINGS = [];
  if (turnEnabled && isLoopbackHost(turnHost) && /Firefox/i.test(navigator.userAgent)) {
    window.WEBRTC_ICE_WARNINGS.push(
      'Firefox 154+ 默认忽略 loopback 地址上的 STUN/TURN（localhost/127.0.0.1）。' +
      '直连可能仍可用，但 relay=1 会失败。请用本机 LAN IP 打开页面，' +
      '或在地址后加 ?turnHost=<本机LAN IP>。'
    );
  }

  /* 日志辅助：从 RTCIceCandidate 中取候选类型（host/srflx/prflx/relay）。 */
  window.iceCandidateType = function (candidate) {
    if (!candidate) return '?';
    if (candidate.type) return candidate.type;
    const match = /\btyp\s+(\w+)/.exec(candidate.candidate || '');
    return match ? match[1] : '?';
  };
})();
