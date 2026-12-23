const STORAGE_KEY = 'emqx_fleet_creds';
const THEME_KEY = 'asic_theme';
const STALE_TIMEOUT_MS = 180000;
const CMD_COOLDOWN_MS = 2000;
let client = null;
const pendingCmds = new Set();
let poolsEditState = null;

const fleetState = {};

/**
 * Экранирует HTML-спецсимволы в строке.
 * @param {*} str Исходное значение.
 * @returns {string} Безопасная для HTML строка.
 */
function esc(str) {
    return String(str ?? '').replace(/[&<>"']/g, m => ({
        '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
    }[m]));
}

/**
 * Выбирает форму слова для числа по правилам русского языка.
 * @param {number} n Число.
 * @param {string} one Форма для 1.
 * @param {string} few Форма для 2–4.
 * @param {string} many Форма для 5+.
 * @returns {string} Подходящая форма слова.
 */
function plural(n, one, few, many) {
    const n10 = n % 10;
    const n100 = n % 100;
    if (n10 === 1 && n100 !== 11) return one;
    if (n10 >= 2 && n10 <= 4 && (n100 < 12 || n100 > 14)) return few;
    return many;
}

/**
 * Форматирует аптайм в секундах в строку «дни, часы, минуты».
 * @param {number} sec Аптайм в секундах.
 * @returns {string} Отформатированная строка.
 */
function formatUptime(sec) {
    if (!sec || sec < 0) return '0 минут';
    const d = Math.floor(sec / 86400);
    const h = Math.floor((sec % 86400) / 3600);
    const m = Math.floor((sec % 3600) / 60);
    const parts = [];
    if (d > 0) parts.push(`${d} ${plural(d, 'день', 'дня', 'дней')}`);
    parts.push(`${h} ${plural(h, 'час', 'часа', 'часов')}`);
    parts.push(`${m} ${plural(m, 'минута', 'минуты', 'минут')}`);
    return parts.join(' ');
}

/**
 * Возвращает время пакета телеметрии для отображения.
 * @param {Object} state Состояние локации.
 * @returns {string} Время пакета или «—».
 */
function formatPacketTime(state) {
    if (state.packetTsMs > 0) {
        const d = new Date(state.packetTsMs);
        if (!isNaN(d.getTime())) {
            const now = new Date();
            const sameDay = d.getFullYear() === now.getFullYear()
                && d.getMonth() === now.getMonth()
                && d.getDate() === now.getDate();
            const time = d.toLocaleTimeString('ru-RU');
            return sameDay ? time : `${d.toLocaleDateString('ru-RU')} ${time}`;
        }
    }
    return state.packetTime || '—';
}

/**
 * Возвращает подробную подсказку о времени пакета телеметрии.
 * @param {Object} state Состояние локации.
 * @returns {string} Текст подсказки.
 */
function packetTimeTitle(state) {
    const retainedNote = state.packetRetained ? ' (retained-пакет)' : '';
    if (state.packetTsMs > 0) {
        const d = new Date(state.packetTsMs);
        if (!isNaN(d.getTime())) {
            return `Время отправки по данным ESP: ${d.toLocaleString('ru-RU')}${retainedNote}`;
        }
    }
    return `Время получения на сайте (в пакете нет ts)${retainedNote}`;
}

/**
 * Обновляет бейдж статуса подключения к брокеру.
 * @param {string} text Текст статуса.
 * @param {string} badgeClass CSS-классы оформления бейджа.
 */
function setStatus(text, badgeClass) {
    const el = document.getElementById('mqtt-status');
    el.textContent = text;
    el.className = `badge ${badgeClass}`;
}

/**
 * Отрисовывает или обновляет секцию локации со списком майнеров.
 * Состояние ESP определяется по свежести последней телеметрии.
 * @param {string} espId Идентификатор контроллера.
 */
function renderLocation(espId) {
    const state = fleetState[espId];
    if (!state || !state.telemetry) return;

    const data = state.telemetry;
    document.getElementById('waiting-msg').classList.add('d-none');

    const container = document.getElementById('locations-container');
    const sectionId = `loc-${espId.replace(/[^a-zA-Z0-9_-]/g, '_')}`;
    let section = document.getElementById(sectionId);

    const openCollapses = new Set();
    if (section) {
        section.querySelectorAll('.collapse.show').forEach(el => openCollapses.add(el.id));
    } else {
        section = document.createElement('section');
        section.id = sectionId;
        section.className = 'card shadow-sm mb-4';
        container.appendChild(section);
    }

    const isStale = Boolean(state.telemetry) && (Date.now() - state.lastSeen) > STALE_TIMEOUT_MS;
    const isEspOnline = Boolean(state.telemetry) && !isStale;

    const espBadge = isEspOnline
        ? `<span class="badge text-bg-success">ESP Online</span>`
        : `<span class="badge text-bg-danger">ESP Offline</span>`;

    const staleWarning = !isEspOnline
        ? `<div class="alert alert-danger rounded-0 mb-0 py-2 px-3 small border-0 border-bottom">
             Связь с контроллером потеряна. Отображаются последние сохранённые данные.
           </div>`
        : '';

    const miners = Array.isArray(data.miners) ? data.miners : [];
    const onlineCount = isEspOnline ? miners.filter(m => m.online).length : 0;

    let onlineBadgeClass = 'text-bg-danger';
    if (isEspOnline && miners.length > 0 && onlineCount === miners.length) {
        onlineBadgeClass = 'text-bg-success';
    } else if (isEspOnline && onlineCount > 0) {
        onlineBadgeClass = 'text-bg-warning';
    }

    let minersHtml = '';
    miners.forEach((m, idx) => {
        const collapseId = `${sectionId}-m-${idx}`;
        const boards = Array.isArray(m.boards) ? m.boards : [];
        const pools = Array.isArray(m.pools) ? m.pools : [];
        const maxTemp = boards.length ? Math.max(...boards.map(b => Number(b.t) || 0)) : 0;
        const hasWarn = Boolean(m.warn && m.warn.trim().length > 0);
        const minerOnline = isEspOnline && m.online;

        let dotClass = 'bg-success';
        let tempClass = 'text-success';
        if (!minerOnline || hasWarn) {
            dotClass = 'bg-danger';
        } else if (maxTemp >= 85) {
            dotClass = 'bg-danger';
            tempClass = 'text-danger';
        } else if (maxTemp >= 75 || m.pool_alert) {
            dotClass = 'bg-warning';
            if (maxTemp >= 75) tempClass = 'text-warning';
        }

        const boardsDetail = boards.length
            ? boards.map((b, i) => `<div>Плата ${i + 1}: <strong>${esc(b.h)}</strong> ${esc(m.unit)} (${esc(b.t)}°C)</div>`).join('')
            : '<div>Нет данных по платам</div>';

        const poolsDetail = pools.length
            ? pools.map(p => {
                const isAlive = p.st === 'Alive';
                const pDot = isAlive ? 'bg-success' : 'bg-danger';
                const acc = Number(p.acc) || 0;
                const rej = Number(p.rej) || 0;
                const accClass = acc > 0 ? 'text-success' : 'text-secondary';
                const rejClass = rej > 0 ? 'text-warning' : 'text-secondary';
                return `
                <div class="d-flex flex-wrap justify-content-between align-items-center gap-2 mb-1">
                    <div class="d-flex align-items-center gap-2 text-truncate" style="max-width: 100%;" title="${esc(p.url)} (${esc(p.st)})">
                        <span class="pool-dot ${pDot}"></span>
                        <span class="text-truncate">${esc(p.url || '—')}</span>
                    </div>
                    <div class="text-nowrap">
                        Принято: <strong class="${accClass}">${acc}</strong> Отклонено: <strong class="${rejClass}">${rej}</strong>
                    </div>
                </div>`;
            }).join('')
            : '<div>Нет данных о пулах</div>';

        const warnBadge = (isEspOnline && hasWarn) ? `<span class="badge text-bg-danger">Warning</span>` : '';
        const poolBadge = (isEspOnline && m.pool_alert) ? `<span class="badge text-bg-warning">Резервный пул</span>` : '';

        let summaryRight = '';
        if (!isEspOnline) {
            summaryRight = `<span class="badge text-bg-secondary">Нет связи с ESP</span>`;
        } else if (m.online) {
            summaryRight = `${warnBadge}${poolBadge}
               <span>Хешрейт: <strong class="text-light">${esc(m.hashrate)} ${esc(m.unit)}</strong></span>
               <span>Макс. темп: <strong class="${tempClass}">${maxTemp}°C</strong></span>`;
        } else {
            summaryRight = `<span class="badge text-bg-danger">Офлайн</span>`;
        }

        const warnBlock = hasWarn
            ? `<div class="alert alert-danger py-2 px-3 mb-3 small"><strong>Warning:</strong> ${esc(m.warn)}</div>`
            : '';

        const staleBlock = !minerOnline
            ? `<div class="alert alert-secondary py-2 px-3 mb-3 small">
                   ${!isEspOnline ? 'Нет связи с контроллером' : 'Майнер офлайн'} — показаны последние известные данные.
               </div>`
            : '';
        const detailsDim = (isEspOnline && !m.online) ? 'opacity-75' : '';

        const isOpen = openCollapses.has(collapseId) ? 'show' : '';
        const disableAttr = isEspOnline ? '' : 'disabled';

        minersHtml += `
        <div class="list-group-item p-0 ${isEspOnline ? '' : 'opacity-75'}">
            <div class="asic-header p-3 d-flex flex-wrap justify-content-between align-items-center gap-2"
                 data-bs-toggle="collapse" data-bs-target="#${collapseId}">
                <div class="d-flex align-items-center gap-2">
                    <span class="status-dot ${dotClass}"></span>
                    <strong>${esc(m.model)}</strong>
                    <span class="text-secondary small">${esc(m.ip)}</span>
                </div>
                <div class="d-flex flex-wrap align-items-center gap-3 small">
                    ${summaryRight}
                    <span class="text-secondary">▼</span>
                </div>
            </div>
            <div id="${collapseId}" class="collapse ${isOpen} border-top bg-body-secondary">
                <div class="p-3 small">
                    ${staleBlock}
                    <div class="${detailsDim}">
                        ${warnBlock}
                        <div class="row g-2 mb-3 pb-2 border-bottom border-secondary-subtle">
                            <div class="col-12 col-lg-4">
                                <span class="text-secondary">Воркер:</span> <code>${esc(m.worker || '—')}</code>
                            </div>
                            <div class="col-12 col-lg-8">
                                <span class="text-secondary">Аптайм:</span> <strong>${formatUptime(m.uptime)}</strong>
                            </div>
                        </div>
                        <div class="row g-3 mb-3">
                            <div class="col-12 col-lg-4">
                                <div class="text-secondary mb-1">Состояние хэш-плат</div>
                                ${boardsDetail}
                            </div>
                            <div class="col-12 col-lg-8">
                                <div class="text-secondary mb-1">Пулы</div>
                                ${poolsDetail}
                            </div>
                        </div>
                    </div>
                    <div class="d-flex flex-wrap gap-2 pt-2 border-top">
                        <button class="btn btn-sm btn-outline-secondary" ${disableAttr}
                            onclick="sendCmd(this, '${esc(espId)}', '${esc(m.ip)}', 'reboot')">
                            Перезагрузить
                        </button>
                        <button class="btn btn-sm btn-outline-secondary" ${disableAttr}
                            onclick="openPoolsModal('${esc(espId)}', '${esc(m.ip)}')">
                            Изменить пулы
                        </button>
                    </div>
                </div>
            </div>
        </div>`;
    });

    const packetTime = formatPacketTime(state);
    const packetTitle = packetTimeTitle(state);

    section.innerHTML = `
        <div class="card-header py-3 d-flex flex-wrap justify-content-between align-items-center gap-2">
            <div>
                <h5 class="mb-0">Локация: ${esc(data.location || espId)}</h5>
                <small class="text-secondary">Контроллер: <code>${esc(espId)}</code> • <span title="${esc(packetTitle)}">Пакет: ${esc(packetTime)}</span></small>
            </div>
            <div class="d-flex align-items-center gap-2">
                <span class="badge ${onlineBadgeClass}">${onlineCount} / ${miners.length} в сети</span>
                ${espBadge}
            </div>
        </div>
        ${staleWarning}
        <div class="list-group list-group-flush">${minersHtml}</div>
    `;
}

/**
 * Генерирует случайный идентификатор команды.
 * @returns {string} 32 hex-символа.
 */
function generateCommandId() {
    if (window.crypto && typeof window.crypto.randomUUID === 'function') {
        return window.crypto.randomUUID().replace(/-/g, '');
    }
    const bytes = new Uint8Array(16);
    if (window.crypto && typeof window.crypto.getRandomValues === 'function') {
        window.crypto.getRandomValues(bytes);
    } else {
        for (let i = 0; i < bytes.length; i++) bytes[i] = Math.floor(Math.random() * 256);
    }
    return Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
}

/**
 * Показывает всплывающее уведомление (toast).
 * @param {string} text Текст уведомления.
 * @param {string} [variant='primary'] Вариант оформления Bootstrap.
 */
function showNotice(text, variant = 'primary') {
    let container = document.getElementById('toast-container');
    if (!container) {
        container = document.createElement('div');
        container.id = 'toast-container';
        container.className = 'toast-container position-fixed bottom-0 end-0 p-3';
        container.style.pointerEvents = 'none';
        container.style.zIndex = '1090';
        document.body.appendChild(container);
    }

    const el = document.createElement('div');
    el.className = `toast align-items-center text-bg-${variant} border-0`;
    el.setAttribute('role', 'status');
    el.setAttribute('aria-live', 'polite');
    el.style.pointerEvents = 'auto';
    const body = document.createElement('div');
    body.className = 'd-flex';
    const msg = document.createElement('div');
    msg.className = 'toast-body';
    msg.textContent = text;
    body.appendChild(msg);
    el.appendChild(body);
    container.appendChild(el);

    if (window.bootstrap && typeof bootstrap.Toast === 'function') {
        el.addEventListener('hidden.bs.toast', () => el.remove());
        new bootstrap.Toast(el, { delay: 4000 }).show();
    } else {
        setTimeout(() => el.remove(), 4000);
    }
}

/**
 * Отправляет retained-команду управления майнером в топик команд ESP.
 * @param {HTMLElement|null} btn Кнопка, блокируемая на время cooldown.
 * @param {string} espId Идентификатор контроллера.
 * @param {string} asicIp IP-адрес майнера.
 * @param {string} action Имя команды (например, reboot).
 */
function sendCmd(btn, espId, asicIp, action) {
    if (!client || !client.connected) {
        showNotice('Нет подключения к брокеру — команда не отправлена.', 'danger');
        return;
    }

    const key = `${espId}|${asicIp}|${action}`;
    if (pendingCmds.has(key)) return;
    if (!confirm(`Отправить команду "${action}" на ${asicIp} (${espId})?`)) return;

    pendingCmds.add(key);
    if (btn) btn.disabled = true;
    setTimeout(() => {
        pendingCmds.delete(key);
        if (btn && btn.isConnected) btn.disabled = false;
    }, CMD_COOLDOWN_MS);

    const topic = `fleet/${espId}/cmd`;
    const payload = {
        id: generateCommandId(),
        ip: asicIp,
        cmd: action,
        ts: Math.floor(Date.now() / 1000)
    };
    client.publish(topic, JSON.stringify(payload), { qos: 1, retain: true }, (err) => {
        if (err) {
            showNotice('Ошибка отправки команды: ' + err.message, 'danger');
        } else {
            showNotice('Команда отправлена. ESP выполнит её при следующем подключении (до ~60 с).', 'success');
        }
    });
}

/**
 * Открывает модальное окно редактирования URL пулов майнера.
 * @param {string} espId Идентификатор контроллера.
 * @param {string} ip IP-адрес майнера.
 */
function openPoolsModal(espId, ip) {
    const st = fleetState[espId];
    const miner = (st && st.telemetry && Array.isArray(st.telemetry.miners))
        ? st.telemetry.miners.find(x => x.ip === ip)
        : null;
    if (!miner) return;

    const pools = Array.isArray(miner.pools) ? miner.pools : [];
    poolsEditState = { espId, ip, pools };

    document.getElementById('pools-modal-target').innerHTML =
        `${esc(miner.model)} <code>${esc(ip)}</code> · ${esc((st.telemetry && st.telemetry.location) || espId)}`;

    const fields = document.getElementById('pools-modal-fields');
    const saveBtn = document.getElementById('btn-pools-save');
    if (!pools.length) {
        fields.innerHTML = '<div class="text-secondary small">У этого майнера нет данных о пулах.</div>';
        saveBtn.disabled = true;
    } else {
        fields.innerHTML = pools.map((p, i) => `
            <div class="mb-3">
                <label class="form-label small text-secondary" for="pool-url-${i}">Пул ${i + 1}</label>
                <input type="text" class="form-control form-control-sm" id="pool-url-${i}"
                       data-pool-index="${i}" value="${esc(p.url || '')}">
            </div>`).join('');
        saveBtn.disabled = false;
    }
    document.getElementById('pools-reboot').checked = true;

    bootstrap.Modal.getOrCreateInstance(document.getElementById('pools-modal')).show();
}

/**
 * Формирует и отправляет retained-команду set_pools с изменёнными URL пулов.
 */
function savePoolsModal() {
    if (!poolsEditState) return;
    if (!client || !client.connected) {
        showNotice('Нет подключения к брокеру — команда не отправлена.', 'danger');
        return;
    }

    const { espId, ip, pools } = poolsEditState;
    const key = `${espId}|${ip}|set_pools`;
    if (pendingCmds.has(key)) return;

    const changes = [];
    pools.forEach((p, i) => {
        const input = document.getElementById(`pool-url-${i}`);
        if (!input) return;
        const newUrl = input.value.trim();
        if (newUrl !== '' && newUrl !== String(p.url || '')) {
            changes.push({ index: i, url: newUrl });
        }
    });
    if (!changes.length) {
        showNotice('Адреса пулов не изменены.', 'secondary');
        return;
    }

    const saveBtn = document.getElementById('btn-pools-save');
    pendingCmds.add(key);
    saveBtn.disabled = true;
    setTimeout(() => {
        pendingCmds.delete(key);
        if (saveBtn.isConnected) saveBtn.disabled = false;
    }, CMD_COOLDOWN_MS);

    const payload = {
        id: generateCommandId(),
        ip,
        cmd: 'set_pools',
        pools: changes,
        reboot: document.getElementById('pools-reboot').checked,
        ts: Math.floor(Date.now() / 1000)
    };
    client.publish(`fleet/${espId}/cmd`, JSON.stringify(payload), { qos: 1, retain: true }, (err) => {
        if (err) {
            showNotice('Ошибка отправки команды: ' + err.message, 'danger');
            return;
        }
        showNotice('Команда отправлена. ESP выполнит её при следующем подключении (до ~60 с).', 'success');
        const modal = bootstrap.Modal.getInstance(document.getElementById('pools-modal'));
        if (modal) modal.hide();
    });
}

document.getElementById('btn-pools-save').addEventListener('click', savePoolsModal);
document.getElementById('pools-modal').addEventListener('hidden.bs.modal', () => {
    document.getElementById('btn-pools-save').disabled = false;
});

/**
 * Подключается к MQTT-брокеру по WebSocket и подписывается на телеметрию.
 * Для retained-пакетов свежесть считается по ts из payload; без ts данные не считаются свежими.
 * @param {{host: string, user: string, pass: string}} creds Учётные данные брокера.
 */
function connectBroker(creds) {
    const errBox = document.getElementById('auth-error');
    errBox.classList.add('d-none');
    setStatus('Подключение...', 'text-bg-warning');

    const url = `wss://${creds.host.trim()}:8084/mqtt`;
    client = mqtt.connect(url, {
        username: creds.user.trim(),
        password: creds.pass,
        clientId: 'web_' + Math.random().toString(16).slice(2, 10),
        clean: true,
        reconnectPeriod: 5000
    });

    client.on('connect', () => {
        localStorage.setItem(STORAGE_KEY, JSON.stringify(creds));
        document.getElementById('auth-card').classList.add('d-none');
        document.getElementById('btn-logout').classList.remove('d-none');
        if (!document.getElementById('locations-container').children.length) {
            document.getElementById('waiting-msg').classList.remove('d-none');
        }
        setStatus('EMQX Online', 'text-bg-success');
        client.subscribe(['fleet/+/telemetry']);
    });

    client.on('message', (topic, message, packet) => {
        const parts = topic.split('/');
        if (parts.length !== 3 || parts[0] !== 'fleet' || parts[2] !== 'telemetry') return;
        const espId = parts[1];

        if (!fleetState[espId]) {
            fleetState[espId] = {
                telemetry: null, lastSeen: 0,
                packetTime: '—', packetTsMs: 0, packetRetained: false
            };
        }

        try {
            const data = JSON.parse(message.toString());
            const tsSec = Number(data.ts);
            const tsMs = (Number.isFinite(tsSec) && tsSec > 0) ? tsSec * 1000 : 0;
            const isRetained = Boolean(packet && packet.retain);

            fleetState[espId].telemetry = data;
            fleetState[espId].packetTsMs = tsMs;
            fleetState[espId].packetRetained = isRetained;
            fleetState[espId].packetTime = new Date().toLocaleTimeString('ru-RU');
            fleetState[espId].lastSeen = isRetained ? tsMs : Date.now();
            renderLocation(espId);
        } catch (e) {
            console.error('Ошибка парсинга JSON:', e);
        }
    });

    client.on('error', (err) => {
        setStatus('Ошибка доступа', 'text-bg-danger');
        errBox.textContent = 'Ошибка подключения: ' + err.message;
        errBox.classList.remove('d-none');
        client.end(true);
        document.getElementById('auth-card').classList.remove('d-none');
    });

    client.on('offline', () => {
        setStatus('Переподключение...', 'text-bg-warning');
    });
}

setInterval(() => {
    Object.keys(fleetState).forEach(espId => {
        const st = fleetState[espId];
        if (st.telemetry && (Date.now() - st.lastSeen) > STALE_TIMEOUT_MS) {
            renderLocation(espId);
        }
    });
}, 5000);

/**
 * Обновляет иконку и подпись кнопки переключения темы.
 */
function updateThemeButton() {
    const isDark = document.documentElement.getAttribute('data-bs-theme') !== 'light';
    const btn = document.getElementById('btn-theme');
    const icon = btn.querySelector('i');
    if (icon) icon.className = isDark ? 'bi bi-sun' : 'bi bi-moon-stars';
    const label = isDark ? 'Переключить на светлую тему' : 'Переключить на тёмную тему';
    btn.title = label;
    btn.setAttribute('aria-label', label);
}

/**
 * Переключает светлую и тёмную тему и сохраняет выбор в localStorage.
 */
function toggleTheme() {
    const next = document.documentElement.getAttribute('data-bs-theme') === 'light' ? 'dark' : 'light';
    document.documentElement.setAttribute('data-bs-theme', next);
    localStorage.setItem(THEME_KEY, next);
    updateThemeButton();
}

/**
 * Отключает MQTT-клиент, удаляет сохранённые учётные данные и перезагружает страницу.
 */
function logout() {
    if (client) client.end(true);
    localStorage.removeItem(STORAGE_KEY);
    location.reload();
}

updateThemeButton();

document.getElementById('auth-form').addEventListener('submit', (e) => {
    e.preventDefault();
    connectBroker({
        host: document.getElementById('inp-host').value,
        user: document.getElementById('inp-user').value,
        pass: document.getElementById('inp-pass').value
    });
});

const saved = localStorage.getItem(STORAGE_KEY);
if (saved) {
    try {
        connectBroker(JSON.parse(saved));
    } catch {
        document.getElementById('auth-card').classList.remove('d-none');
    }
} else {
    document.getElementById('auth-card').classList.remove('d-none');
}
