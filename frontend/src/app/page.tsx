'use client';

import { useEffect, useState, useRef, useCallback } from 'react';

/* ==================== TYPES ==================== */

type TrainState = 'MOVING' | 'OBSTACLE_EVALUATING' | 'TRAIN_DETECTED' | 'OBSTACLE_DETECTED' | 'MANUAL_STOPPED' | 'BLOCKED';

interface TrainData {
  trainId: string;
  track: string;
  state: TrainState;
  distanceCm: number;
  angleDeg: number;
  speedPwm: number;
  timestamp: number;
  localTimestamp?: number;
  reason?: string;
}

interface ActivityEntry {
  time: string;
  text: string;
  color: 'green' | 'red' | 'amber' | 'blue';
}

interface AlertEntry {
  id: string;
  trainId: string;
  type: string;
  distanceCm: number;
  timestamp: number;
  expiresAt: number;
  active: boolean;
}

interface SessionStats {
  firstSeen: number;
  alertCount: number;
  maxSpeed: number;
}

/* ==================== HELPERS ==================== */

const STATE_LABELS: Record<string, string> = {
  MOVING: 'Moving',
  OBSTACLE_EVALUATING: 'Evaluating',
  TRAIN_DETECTED: 'Train Alert',
  OBSTACLE_DETECTED: 'Obstacle',
  MANUAL_STOPPED: 'Idle',
  BLOCKED: 'Blocked',
};

const ALERT_STATES = ['TRAIN_DETECTED', 'OBSTACLE_DETECTED', 'BLOCKED'];
const ALERT_PERSIST_MS = 5000;

function stateColor(state: TrainState): string {
  if (ALERT_STATES.includes(state)) return 'danger';
  if (state === 'MOVING') return 'safe';
  if (state === 'OBSTACLE_EVALUATING') return 'warning';
  return 'neutral';
}

function formatTime(d: Date): string {
  return d.toLocaleTimeString('en-US', { hour12: false, hour: '2-digit', minute: '2-digit', second: '2-digit' });
}

function formatUptime(ms: number): string {
  const s = Math.floor(ms / 1000);
  const m = Math.floor(s / 60);
  const h = Math.floor(m / 60);
  if (h > 0) return `${h}h ${m % 60}m`;
  if (m > 0) return `${m}m ${s % 60}s`;
  return `${s}s`;
}

/* ==================== DASHBOARD ==================== */

export default function Dashboard() {
  const [trains, setTrains] = useState<Record<string, TrainData>>({});
  const [connected, setConnected] = useState(false);
  const [loading, setLoading] = useState(true);
  const [activityLog, setActivityLog] = useState<Record<string, ActivityEntry[]>>({ A: [], B: [] });
  const [alerts, setAlerts] = useState<AlertEntry[]>([]);
  const [sessionStats, setSessionStats] = useState<Record<string, SessionStats>>({});
  const prevStatesRef = useRef<Record<string, string>>({});

  // --- Loading screen timer ---
  useEffect(() => {
    const timer = setTimeout(() => setLoading(false), 2400);
    return () => clearTimeout(timer);
  }, []);

  // --- SSE connection ---
  useEffect(() => {
    let eventSource: EventSource;
    let reconnectTimer: ReturnType<typeof setTimeout>;
    let isMounted = true;

    const processTrainData = (data: TrainData) => {
      if (data.trainId && data.state) {
        const id = data.trainId;
        setTrains(prev => ({
          ...prev,
          [id]: { ...prev[id], ...data, localTimestamp: Date.now() }
        }));

        // Session stats
        setSessionStats(prev => {
          const existing = prev[id] || { firstSeen: Date.now(), alertCount: 0, maxSpeed: 0 };
          return {
            ...prev,
            [id]: {
              firstSeen: existing.firstSeen,
              alertCount: existing.alertCount + (ALERT_STATES.includes(data.state) && !ALERT_STATES.includes(prevStatesRef.current[id]) ? 1 : 0),
              maxSpeed: Math.max(existing.maxSpeed, data.speedPwm || 0),
            }
          };
        });

        // Alert system
        const previousState = prevStatesRef.current[id];
        if (ALERT_STATES.includes(data.state) && previousState !== data.state) {
          const newAlert: AlertEntry = {
            id: `${id}-${Date.now()}`,
            trainId: id,
            type: data.state,
            distanceCm: data.distanceCm,
            timestamp: Date.now(),
            expiresAt: Date.now() + ALERT_PERSIST_MS,
            active: true,
          };
          setAlerts(prev => [newAlert, ...prev].slice(0, 20));
        }

        // Activity log
        if (previousState && previousState !== data.state) {
          const entry: ActivityEntry = {
            time: formatTime(new Date()),
            text: `${STATE_LABELS[previousState] || previousState} → ${STATE_LABELS[data.state] || data.state}`,
            color: stateColor(data.state) === 'danger' ? 'red' : stateColor(data.state) === 'safe' ? 'green' : 'amber',
          };
          setActivityLog(prev => ({
            ...prev,
            [id]: [entry, ...(prev[id] || [])].slice(0, 15),
          }));
        }
        prevStatesRef.current[id] = data.state;
      }
    };

    const connect = () => {
      eventSource = new EventSource('/api/events');
      eventSource.onopen = () => setConnected(true);
      eventSource.onmessage = (event) => {
        try {
          const data = JSON.parse(event.data);
          if (data.type === 'snapshot' && data.trains) {
            setConnected(data.connected);
            Object.values(data.trains).forEach((t) => processTrainData(t as TrainData));
            return;
          }
          processTrainData(data);
        } catch (e) { console.error('SSE parse error', e); }
      };
      eventSource.onerror = () => {
        if (isMounted) {
          setConnected(false);
          eventSource.close();
          reconnectTimer = setTimeout(connect, 2000);
        }
      };
    };

    connect();
    return () => {
      isMounted = false;
      clearTimeout(reconnectTimer);
      if (eventSource) eventSource.close();
    };
  }, []);

  // --- Clock & alert expiry ---
  const [now, setNow] = useState<number>(0);
  useEffect(() => {
    setNow(Date.now());
    const timer = setInterval(() => {
      const current = Date.now();
      setNow(current);
      // Update alert active status
      setAlerts(prev => prev
        .map(a => ({
          ...a,
          active: ALERT_STATES.includes(trains[a.trainId]?.state),
        }))
        .filter(a => a.active || current < a.expiresAt)
      );
    }, 1000);
    return () => clearInterval(timer);
  }, [trains]);

  const sendCommand = useCallback((trainId: string, cmd: string) => {
    fetch('/api/command', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ command: cmd, targetTrain: trainId }),
    }).catch(err => console.error('Command error:', err));
  }, []);

  const dismissAlerts = () => setAlerts([]);

  const trainIds = ['A', 'B'];
  const onlineCount = trainIds.filter(id => {
    const t = trains[id];
    return t && t.localTimestamp && (now - t.localTimestamp < 3000);
  }).length;

  return (
    <>
      {/* ===== LOADING SCREEN ===== */}
      <div className={`loading-screen ${!loading ? 'fade-out' : ''}`}>
        <div className="loading-logo">
          <div className="loading-ring" />
          <div className="loading-ring" />
          <div className="loading-ring" />
          <div className="loading-eye">👁️</div>
        </div>
        <div className="loading-title">DRISHTI</div>
        <div className="loading-subtitle">Intelligent Rail Surveillance</div>
        <div className="loading-bar">
          <div className="loading-bar-fill" />
        </div>
      </div>

      {/* ===== AMBIENT BACKGROUND ===== */}
      <div className="mesh-bg">
        <div className="mesh-blob" />
        <div className="mesh-blob" />
        <div className="mesh-blob" />
      </div>

      {/* ===== APP ===== */}
      <div className="app-wrapper">
        {/* TOP BAR */}
        <div className="topbar">
          <div className="topbar-left">
            <div className="topbar-logo">👁️</div>
            <span className="topbar-title">DRISHTI</span>
            <span className="topbar-subtitle">Intelligent Rail Surveillance</span>
          </div>
          <div className="topbar-right">
            <div className="topbar-indicator">
              <span className={`indicator-dot ${connected ? 'online' : 'offline'}`} />
              {connected ? 'Connected' : 'Disconnected'}
            </div>
          </div>
        </div>

        {/* SYSTEM BAR */}
        <div className="system-bar">
          <div className="sys-chip">Units: <span className="sys-val">{onlineCount}/{trainIds.length}</span></div>
          <div className="sys-chip">Time: <span className="sys-val">{now > 0 ? formatTime(new Date(now)) : '--:--:--'}</span></div>
          <div className="sys-chip">Rate: <span className="sys-val">250ms</span></div>
          <div className="sys-chip">Safe: <span className="sys-val">25cm</span></div>
          <div className="sys-chip">E-Brake: <span className="sys-val">10cm</span></div>
          <div className="sys-chip">Sweep: <span className="sys-val">0°–180°</span></div>
        </div>

        {/* PERSISTENT ALERT PANEL (Removed) */}

        {/* MAIN DASHBOARD */}
        <div className="dashboard-main">
          <div className="panels-row">
            {trainIds.map(id => {
              const t = trains[id];
              const isOffline = !t || !t.localTimestamp || (now - t.localTimestamp > 3000);
              const isAlert = t && ALERT_STATES.includes(t?.state);
              const trackLetter = t?.track || 'A';
              const latency = t?.localTimestamp ? Math.min(now - t.localTimestamp, 9999) : 0;
              const speedPct = t ? Math.round((t.speedPwm / 255) * 100) : 0;
              const stats = sessionStats[id];

              return (
                <div key={id} className={`train-card ${isAlert ? 'alert-state' : ''}`}>
                  {/* HEADER */}
                  <div className="card-header">
                    <div className="card-header-left">
                      <div className={`train-avatar train-${id.toLowerCase()}`}>{id}</div>
                      <div>
                        <div className="card-train-name">Train {id}</div>
                        <div className="card-train-id">UNIT-{id}-001</div>
                      </div>
                    </div>
                    <span className={`status-badge ${isOffline ? 'offline' : 'online'}`}>
                      {isOffline ? 'Offline' : 'Online'}
                    </span>
                  </div>

                  {t && !isOffline ? (
                    <div className="card-body">
                      {/* SECTION: TELEMETRY */}
                      <div className="section-header">Telemetry</div>
                      <div className="metrics-row">
                        <div className="metric">
                          <span className="metric-label">Status</span>
                          <span className={`metric-value ${stateColor(t.state)}`}>
                            {STATE_LABELS[t.state] || t.state}
                          </span>
                        </div>
                        <div className="metric">
                          <span className="metric-label">Distance</span>
                          <span className={`metric-value ${t.distanceCm < 10 ? 'danger' : t.distanceCm < 25 ? 'warning' : 'safe'}`}>
                            {t.distanceCm === 999 ? 'Clear' : `${t.distanceCm}cm`}
                          </span>
                        </div>
                        <div className="metric">
                          <span className="metric-label">Speed</span>
                          <span className={`metric-value ${t.speedPwm > 0 ? 'info' : 'neutral'}`}>
                            {speedPct}%
                          </span>
                        </div>
                        <div className="metric">
                          <span className="metric-label">Servo</span>
                          <span className="metric-value neutral">{t.angleDeg}°</span>
                        </div>
                      </div>

                      {/* SECTION: PROXIMITY */}
                      <div className="section-header">Proximity</div>
                      <div className="distance-bar-wrap">
                        <div className="distance-bar-header">
                          <span className="metric-label">Range</span>
                          <span className={`metric-label ${t.distanceCm < 10 ? 'danger-text' : t.distanceCm < 25 ? 'warning-text' : 'safe-text'}`}>
                            {t.distanceCm === 999 ? 'No obstacle' : `${t.distanceCm}cm`}
                          </span>
                        </div>
                        <div className="distance-bar-track">
                          <div
                            className={`distance-bar-fill ${t.distanceCm < 10 ? 'critical' : t.distanceCm < 25 ? 'warn' : 'ok'}`}
                            style={{ width: `${t.distanceCm === 999 ? 100 : Math.min((t.distanceCm / 200) * 100, 100)}%` }}
                          />
                          <div className="distance-bar-threshold" style={{ left: '12.5%' }} />
                        </div>
                      </div>

                      {/* SECTION: TRACK POSITION */}
                      <div className="section-header">Track Position</div>
                      <div className="track-visual">
                        <div className="track-visual-header">
                          <span className="track-visual-title">Live Position</span>
                          <span className={`track-visual-label track-${trackLetter.toLowerCase()}-label`}>
                            {trackLetter === 'N' ? '⚠ Derailed' : `Track ${trackLetter}`}
                          </span>
                        </div>
                        <div className="track-diagram">
                          <div className={`track-line track-a-line ${trackLetter === 'A' ? 'active-track' : ''}`}>
                            <span className="track-line-label left">A</span>
                          </div>
                          <div className={`track-line track-b-line ${trackLetter === 'B' ? 'active-track' : ''}`}>
                            <span className="track-line-label left">B</span>
                          </div>
                          <div
                            className={`train-marker on-${trackLetter.toLowerCase()}`}
                            style={{ left: '45%' }}
                          >
                            {id}
                          </div>
                          <span className={`direction-arrow ${t.speedPwm > 0 ? 'moving' : 'stopped'}`}
                            style={{ top: trackLetter === 'A' ? '14px' : trackLetter === 'B' ? '44px' : '0px' }}>
                            {t.speedPwm > 0 ? '▶▶' : '—'}
                          </span>
                        </div>
                      </div>

                      {/* Blocked Alert (Localized) */}
                      {(() => {
                        const trainAlerts = alerts.filter(a => a.trainId === id);
                        if (trainAlerts.length > 0) {
                          const alert = trainAlerts[0];
                          return (
                            <div className="blocked-alert" style={{ opacity: alert.active ? 1 : 0.7 }}>
                              <span style={{ fontSize: '1.1rem', marginRight: '0.3rem' }}>🚨</span>
                              <div style={{ flex: 1 }}>
                                {alert.type === 'TRAIN_DETECTED' ? 'Collision Risk — Train Detected' :
                                 alert.type === 'OBSTACLE_DETECTED' ? 'Obstacle Detected' :
                                 'Movement Blocked'}
                                {alert.distanceCm !== 999 ? ` at ${alert.distanceCm}cm` : ''}
                              </div>
                              {!alert.active && (
                                <span className="alert-timer" style={{ 
                                  marginLeft: 'auto', 
                                  fontSize: '0.65rem',
                                  background: 'rgba(255,255,255,0.1)',
                                  padding: '0.1rem 0.4rem',
                                  borderRadius: '10px'
                                }}>
                                  {Math.max(0, Math.ceil((alert.expiresAt - now) / 1000))}s
                                </span>
                              )}
                            </div>
                          );
                        }
                        return null;
                      })()}

                      {/* SECTION: RADAR & CONTROLS */}
                      <div className="section-header">Radar & Control</div>
                      <div className="radar-controls-row">
                        <div className="radar-section">
                          <div className="radar-header">
                            <span className="radar-label">Radar</span>
                            <span className={`radar-reading ${t.distanceCm < 25 ? 'danger' : 'safe'}`}>
                              {t.distanceCm === 999 ? '— cm' : `${t.distanceCm}cm`} @ {t.angleDeg}°
                            </span>
                          </div>
                          <div style={{ width: '100%', aspectRatio: '340/190', position: 'relative' }}>
                            <RadarCanvas
                              distanceCm={t.distanceCm}
                              angleDeg={t.angleDeg}
                              safeDistance={25}
                            />
                          </div>
                        </div>

                        <div className="control-section">
                          <div className="control-label">Manual Control</div>
                          <div className="control-pad">
                            <div className="ctrl-row">
                              <button className="ctrl-btn forward"
                                onPointerDown={() => sendCommand(id, 'MOVE_FORWARD')}
                                onPointerUp={() => sendCommand(id, 'STOP')}
                                onPointerLeave={() => sendCommand(id, 'STOP')}
                                onPointerCancel={() => sendCommand(id, 'STOP')}
                                onContextMenu={e => e.preventDefault()}
                                disabled={t.state === 'BLOCKED'}>▲ FWD</button>
                            </div>
                            <div className="ctrl-row">
                              <button className="ctrl-btn turn"
                                onPointerDown={() => sendCommand(id, 'TURN_LEFT')}
                                onPointerUp={() => sendCommand(id, 'STOP')}
                                onPointerLeave={() => sendCommand(id, 'STOP')}
                                onPointerCancel={() => sendCommand(id, 'STOP')}
                                onContextMenu={e => e.preventDefault()}
                                disabled={t.state === 'BLOCKED'}>◀ L</button>
                              <button className="ctrl-btn stop-btn"
                                onClick={() => sendCommand(id, 'STOP')}
                                onContextMenu={e => e.preventDefault()}>■</button>
                              <button className="ctrl-btn turn"
                                onPointerDown={() => sendCommand(id, 'TURN_RIGHT')}
                                onPointerUp={() => sendCommand(id, 'STOP')}
                                onPointerLeave={() => sendCommand(id, 'STOP')}
                                onPointerCancel={() => sendCommand(id, 'STOP')}
                                onContextMenu={e => e.preventDefault()}
                                disabled={t.state === 'BLOCKED'}>R ▶</button>
                            </div>
                            <div className="ctrl-row">
                              <button className="ctrl-btn backward"
                                onPointerDown={() => sendCommand(id, 'MOVE_BACKWARD')}
                                onPointerUp={() => sendCommand(id, 'STOP')}
                                onPointerLeave={() => sendCommand(id, 'STOP')}
                                onPointerCancel={() => sendCommand(id, 'STOP')}
                                onContextMenu={e => e.preventDefault()}>▼ REV</button>
                            </div>
                          </div>

                          {/* Speed Gauge */}
                          <div className="gauge-container" style={{ marginTop: '0.6rem' }}>
                            <SpeedGauge percent={speedPct} />
                          </div>
                        </div>
                      </div>

                      {/* SECTION: SESSION */}
                      <div className="section-header">Session</div>
                      <div className="session-stats">
                        <div className="stat-chip">
                          <span className="stat-value">{stats ? formatUptime(now - stats.firstSeen) : '—'}</span>
                          <span className="stat-label">Uptime</span>
                        </div>
                        <div className="stat-chip">
                          <span className="stat-value">{stats?.alertCount ?? 0}</span>
                          <span className="stat-label">Alerts</span>
                        </div>
                        <div className="stat-chip">
                          <span className="stat-value">{stats ? `${Math.round((stats.maxSpeed / 255) * 100)}%` : '—'}</span>
                          <span className="stat-label">Peak Speed</span>
                        </div>
                      </div>

                      {/* SECTION: DIAGNOSTICS */}
                      <div className="latency-row">
                        <span className="latency-chip">Latency: {latency < 1000 ? `${latency}ms` : `${(latency / 1000).toFixed(1)}s`}</span>
                        <span className="latency-chip">Track: {trackLetter === 'N' ? 'Derailed' : trackLetter}</span>
                        <span className="latency-chip">Motor: {t.speedPwm > 0 ? '● Active' : '○ Idle'}</span>
                      </div>

                      {/* SECTION: EVENT LOG */}
                      {(activityLog[id]?.length ?? 0) > 0 && (
                        <div className="activity-section">
                          <div className="activity-label">Event Log</div>
                          <div className="activity-list">
                            {activityLog[id].map((entry, i) => (
                              <div key={i} className="activity-item">
                                <span className="activity-time">{entry.time}</span>
                                <span className={`activity-dot ${entry.color}`} />
                                <span>{entry.text}</span>
                              </div>
                            ))}
                          </div>
                        </div>
                      )}
                    </div>
                  ) : (
                    <div className="offline-placeholder">
                      <div className="offline-icon">📡</div>
                      <div className="offline-text">Awaiting telemetry</div>
                      <div className="offline-sub">Ensure ESP32 is powered and on the same network</div>
                    </div>
                  )}
                </div>
              );
            })}
          </div>
        </div>

        {/* FOOTER */}
        <div className="footer">
          <div className="footer-brand">
            Powered by <span className="footer-team">Sanchar.io</span>
            <span className="footer-version">v2.0.0</span>
          </div>
        </div>
      </div>
    </>
  );
}

/* ==================== SPEED GAUGE ==================== */

function SpeedGauge({ percent }: { percent: number }) {
  const radius = 30;
  const stroke = 6;
  const cx = 40;
  const cy = 42;
  const circumference = Math.PI * radius;
  const offset = circumference - (percent / 100) * circumference;
  const color = percent === 0 ? 'var(--text-muted)' : percent < 50 ? 'var(--green)' : percent < 80 ? 'var(--amber)' : 'var(--red)';

  return (
    <>
      <svg className="gauge-svg" viewBox="0 0 80 50">
        <path
          className="gauge-bg"
          d={`M ${cx - radius} ${cy} A ${radius} ${radius} 0 0 1 ${cx + radius} ${cy}`}
          strokeWidth={stroke}
          fill="none"
          stroke="rgba(255,255,255,0.05)"
          strokeLinecap="round"
        />
        <path
          className="gauge-fill"
          d={`M ${cx - radius} ${cy} A ${radius} ${radius} 0 0 1 ${cx + radius} ${cy}`}
          strokeWidth={stroke}
          fill="none"
          stroke={color}
          strokeLinecap="round"
          strokeDasharray={circumference}
          strokeDashoffset={offset}
          style={{ transition: 'stroke-dashoffset 0.5s cubic-bezier(0.16,1,0.3,1), stroke 0.3s ease' }}
        />
      </svg>
      <span className="gauge-label" style={{ color }}>{percent}%</span>
      <span className="gauge-sublabel">Power</span>
    </>
  );
}

/* ==================== RADAR ==================== */

interface RadarProps {
  distanceCm: number;
  angleDeg: number;
  safeDistance: number;
}

interface RadarBlip {
  angle: number;
  dist: number;
  time: number;
}

function RadarCanvas({ distanceCm, angleDeg, safeDistance }: RadarProps) {
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const blipsRef = useRef<RadarBlip[]>([]);
  const animRef = useRef<number>(0);

  useEffect(() => {
    if (distanceCm < 999 && distanceCm > 0) {
      blipsRef.current.push({ angle: angleDeg, dist: distanceCm, time: Date.now() });
    }
    const cutoff = Date.now() - 5000;
    blipsRef.current = blipsRef.current.filter(b => b.time > cutoff);
  }, [distanceCm, angleDeg]);

  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    const ctx = canvas.getContext('2d');
    if (!ctx) return;

    const draw = () => {
      const W = canvas.width;
      const H = canvas.height;
      const cx = W / 2;
      const cy = H - 12;
      const maxR = H - 24;

      ctx.clearRect(0, 0, W, H);

      // Background glow
      const bgGrad = ctx.createRadialGradient(cx, cy, 0, cx, cy, maxR);
      bgGrad.addColorStop(0, 'rgba(0, 229, 255, 0.04)');
      bgGrad.addColorStop(1, 'rgba(0, 0, 0, 0)');
      ctx.fillStyle = bgGrad;
      ctx.fillRect(0, 0, W, H);

      // Danger zone fill
      const safeR = (safeDistance / 200) * maxR;
      ctx.beginPath();
      ctx.arc(cx, cy, safeR, Math.PI, 0, false);
      ctx.lineTo(cx, cy);
      ctx.closePath();
      ctx.fillStyle = 'rgba(255, 23, 68, 0.04)';
      ctx.fill();

      // Range rings
      [50, 100, 150, 200].forEach(r => {
        const rPx = (r / 200) * maxR;
        ctx.beginPath();
        ctx.arc(cx, cy, rPx, Math.PI, 0, false);
        ctx.strokeStyle = 'rgba(120,130,255,0.07)';
        ctx.lineWidth = 1;
        ctx.stroke();
        ctx.fillStyle = 'rgba(120,130,255,0.3)';
        ctx.font = '9px JetBrains Mono, monospace';
        ctx.fillText(`${r}`, cx + rPx + 3, cy - 3);
      });

      // Safe zone ring
      ctx.beginPath();
      ctx.arc(cx, cy, safeR, Math.PI, 0, false);
      ctx.strokeStyle = 'rgba(255, 23, 68, 0.3)';
      ctx.lineWidth = 1;
      ctx.setLineDash([3, 3]);
      ctx.stroke();
      ctx.setLineDash([]);

      // Critical zone (10cm)
      const critR = (10 / 200) * maxR;
      ctx.beginPath();
      ctx.arc(cx, cy, critR, Math.PI, 0, false);
      ctx.strokeStyle = 'rgba(255, 23, 68, 0.5)';
      ctx.lineWidth = 1.5;
      ctx.stroke();

      // Angle guides
      for (let a = 0; a <= 180; a += 45) {
        const rad = (Math.PI * a) / 180;
        ctx.beginPath();
        ctx.moveTo(cx, cy);
        ctx.lineTo(cx + Math.cos(Math.PI - rad) * maxR, cy - Math.sin(rad) * maxR);
        ctx.strokeStyle = 'rgba(120,130,255,0.04)';
        ctx.lineWidth = 1;
        ctx.stroke();
      }

      // Sweep glow trail
      const sweepRad = (Math.PI * angleDeg) / 180;
      const trailAngle = 15;
      const trailStart = sweepRad - (trailAngle * Math.PI / 180);
      ctx.beginPath();
      ctx.moveTo(cx, cy);
      ctx.arc(cx, cy, maxR, Math.PI - sweepRad, Math.PI - trailStart, false);
      ctx.closePath();
      const trailGrad = ctx.createRadialGradient(cx, cy, 0, cx, cy, maxR);
      trailGrad.addColorStop(0, 'rgba(0, 229, 255, 0.08)');
      trailGrad.addColorStop(1, 'rgba(0, 229, 255, 0.01)');
      ctx.fillStyle = trailGrad;
      ctx.fill();

      // Sweep line
      const sx = cx + Math.cos(Math.PI - sweepRad) * maxR;
      const sy = cy - Math.sin(sweepRad) * maxR;
      const sweepGrad = ctx.createLinearGradient(cx, cy, sx, sy);
      sweepGrad.addColorStop(0, 'rgba(0, 229, 255, 0.8)');
      sweepGrad.addColorStop(1, 'rgba(0, 229, 255, 0.03)');
      ctx.beginPath();
      ctx.moveTo(cx, cy);
      ctx.lineTo(sx, sy);
      ctx.strokeStyle = sweepGrad;
      ctx.lineWidth = 1.5;
      ctx.stroke();

      // Blips
      const nowMs = Date.now();
      blipsRef.current.forEach(blip => {
        const alpha = Math.max(0, 1 - (nowMs - blip.time) / 5000);
        if (alpha <= 0) return;
        const bRad = (Math.PI * blip.angle) / 180;
        const bR = (Math.min(blip.dist, 200) / 200) * maxR;
        const bx = cx + Math.cos(Math.PI - bRad) * bR;
        const by = cy - Math.sin(bRad) * bR;
        const isDanger = blip.dist < safeDistance;

        ctx.beginPath();
        ctx.arc(bx, by, 6, 0, 2 * Math.PI);
        ctx.fillStyle = isDanger ? `rgba(255,23,68,${alpha * 0.2})` : `rgba(0,229,255,${alpha * 0.15})`;
        ctx.fill();

        ctx.beginPath();
        ctx.arc(bx, by, 2.5, 0, 2 * Math.PI);
        ctx.fillStyle = isDanger ? `rgba(255,23,68,${alpha})` : `rgba(0,229,255,${alpha})`;
        ctx.fill();
      });

      // Current distance label
      if (distanceCm < 999) {
        const cRad = (Math.PI * angleDeg) / 180;
        const cR = (Math.min(distanceCm, 200) / 200) * maxR;
        const lx = cx + Math.cos(Math.PI - cRad) * cR;
        const ly = cy - Math.sin(cRad) * cR;
        ctx.fillStyle = distanceCm < safeDistance ? '#ff1744' : '#00e5ff';
        ctx.font = 'bold 10px JetBrains Mono, monospace';
        ctx.fillText(`${distanceCm}cm`, lx + 7, ly - 5);
      }

      // Center dot
      ctx.fillStyle = 'rgba(0,229,255,0.4)';
      ctx.font = '8px JetBrains Mono, monospace';
      ctx.textAlign = 'center';
      ctx.fillText('●', cx, cy + 8);
      ctx.textAlign = 'start';

      animRef.current = requestAnimationFrame(draw);
    };

    draw();
    return () => cancelAnimationFrame(animRef.current);
  }, [distanceCm, angleDeg, safeDistance]);

  return <canvas ref={canvasRef} width={340} height={190} className="radar-canvas" style={{ width: '100%', height: '100%', objectFit: 'contain' }} />;
}
