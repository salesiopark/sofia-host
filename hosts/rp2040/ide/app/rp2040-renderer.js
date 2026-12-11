// RP2040 renderer plugin for sofia-ide:
// Adds a draggable RP2040 toolbar group and RP2040 menu for:
//   (1) Checking USB connection status (Sofia CDC board / BOOTSEL RPI-RP2 drive / disconnected)
//   (2) Flashing sofia-rp2040.uf2 firmware onto RP2040 directly from the IDE
/* global window, document */
'use strict';

function setupRp2040(ide) {
  const { appendOutput, closeModal, openModal, showPanel } = ide;
  const ask = (channel) => (...args) => ide.S.plugin.invoke(channel, ...args);
  const api = {
    status: ask('rp:status'),
    flashUf2: ask('rp:flashFirmware'),
    pickUf2: ask('rp:pickFirmware'),
    stop: ask('rp:stop'),
    erase: ask('rp:erase'),
    bootsel: ask('rp:bootsel'),
    uf2Path: ask('rp:firmwareInfo'),
  };

  let lastStatus = null;
  let busy = false;

  // Put RP2040 buttons inside the plugin's own draggable toolbar group
  const group = ide.toolbarGroup();
  const statusBtn = document.createElement('button');
  statusBtn.id = 'btn-rp2040-status';
  statusBtn.className = 'tb-btn rp2040-btn';
  statusBtn.title = 'RP2040 USB 연결 상태 확인 (클릭하여 새로고침 및 상세 보기)';
  statusBtn.innerHTML = '<span class="rp2040-dot dot-off" aria-hidden="true"></span><span class="rp2040-label">RP2040 확인 중...</span>';

  const flashBtn = document.createElement('button');
  flashBtn.id = 'btn-rp2040-flash';
  flashBtn.className = 'tb-btn tb-tool rp2040-btn';
  flashBtn.title = 'RP2040 보드에 Sofia 실행기 펌웨어(.uf2)를 저장한다';
  flashBtn.textContent = '⬇ 펌웨어 저장';

  group.appendChild(statusBtn);
  group.appendChild(flashBtn);

  function updateToolbarBadge(st) {
    lastStatus = st;
    const dot = statusBtn.querySelector('.rp2040-dot');
    const lbl = statusBtn.querySelector('.rp2040-label');
    dot.className = 'rp2040-dot';
    if (!st) {
      dot.classList.add('dot-off');
      lbl.textContent = 'RP2040: 미확인';
      return;
    }
    if (st.status === 'sofia') {
      dot.classList.add('dot-ok');
      lbl.textContent = `RP2040: ${st.port}`;
      statusBtn.title = st.message || `RP2040 연결됨 (${st.port})`;
    } else if (st.status === 'bootsel') {
      dot.classList.add('dot-bootsel');
      lbl.textContent = `RP2040: BOOTSEL (${st.drive})`;
      statusBtn.title = st.message || `BOOTSEL 드라이브 감지 (${st.drive})`;
    } else if (st.status === 'serial_other') {
      dot.classList.add('dot-warn');
      lbl.textContent = 'RP2040: 펌웨어 미설치';
      statusBtn.title = st.message || '시리얼 포트 감지됨 (Sofia 펌웨어 미응답)';
    } else {
      dot.classList.add('dot-off');
      lbl.textContent = 'RP2040: 미연결';
      statusBtn.title = st.message || '연결된 RP2040 보드 없음';
    }
  }

  async function refreshStatus(silent = false) {
    if (busy) {
      return lastStatus;
    }
    busy = true;
    const lbl = statusBtn.querySelector('.rp2040-label');
    if (!silent) {
      lbl.textContent = 'RP2040 확인 중...';
    }
    try {
      const st = await api.status();
      updateToolbarBadge(st);
      return st;
    } finally {
      busy = false;
    }
  }

  function makeInfoRows(st) {
    const rows = [];
    if (st.status === 'sofia' && st.info) {
      const inf = st.info;
      const slotName = inf.active_slot === 0 ? 'Slot A' : inf.active_slot === 1 ? 'Slot B' : '없음';
      rows.push(['연결 상태', `정상 연결 (Sofia 펌웨어 동작 중)`]);
      rows.push(['USB 포트', st.port]);
      rows.push(['펌웨어 버전', inf.fw_version]);
      rows.push(['보드 ID', inf.board_id]);
      rows.push(['실행 상태', `${inf.state} (활성 슬롯: ${slotName})`]);
      rows.push(['VM 메모리 풀', `${Math.round(inf.vm_pool_bytes / 1024)} KB (최대 로드 .sfc: ${Math.round(inf.max_loadable_sfc_bytes / 1024)} KB)`]);
      rows.push(['Host API 해시', `0x${(inf.host_api_hash >>> 0).toString(16).toUpperCase().padStart(8, '0')}`]);
    } else if (st.status === 'bootsel') {
      rows.push(['연결 상태', 'BOOTSEL 모드 (펌웨어 저장 준비 완료)']);
      rows.push(['드라이브', st.drive]);
      rows.push(['안내', '아래 [펌웨어 저장] 버튼을 누르면 sofia-rp2040.uf2가 바로 보드에 기록됩니다.']);
    } else if (st.status === 'serial_other') {
      const plist = (st.ports || []).map((p) => p.port).join(', ');
      rows.push(['연결 상태', '시리얼 포트 감지됨 (Sofia 펌웨어 미응답)']);
      rows.push(['감지된 포트', plist || '없음']);
      rows.push(['안내', 'RP2040에 아직 Sofia 펌웨어가 설치되지 않았습니다. BOOTSEL 버튼을 누른 채 USB를 연결한 뒤 펌웨어를 저장해 주세요.']);
    } else {
      rows.push(['연결 상태', '미연결']);
      rows.push(['안내', 'RP2040 보드를 USB로 연결해 주세요. 최초 펌웨어 설치 시 BOOTSEL 버튼을 누른 채 연결합니다.']);
    }
    rows.push([
      '내장 UF2 파일',
      st.uf2_ready
        ? `준비됨 (${(st.uf2_size / 1024).toFixed(1)} KB)`
        : '없음 (python build.py --uf2 로 빌드 필요)',
    ]);
    return rows;
  }

  async function openStatusModal() {
    const st = await refreshStatus(false);
    const wrap = document.createElement('div');
    wrap.className = 'rp2040-modal';

    const banner = document.createElement('div');
    banner.className = `rp2040-banner status-${st.status || 'disconnected'}`;
    banner.textContent = st.message || '상태를 확인했습니다.';
    wrap.appendChild(banner);

    const table = document.createElement('table');
    table.className = 'rp2040-table';
    for (const [k, v] of makeInfoRows(st)) {
      const tr = document.createElement('tr');
      const th = document.createElement('th');
      const td = document.createElement('td');
      th.textContent = k;
      td.textContent = v;
      tr.appendChild(th);
      tr.appendChild(td);
      table.appendChild(tr);
    }
    wrap.appendChild(table);

    const actions = [
      { label: '다시 확인', onClick: () => openStatusModal() },
      { label: '펌웨어 저장...', primary: st.status !== 'sofia', onClick: () => { closeModal(); openFlashModal(); } },
      { label: '닫기', primary: st.status === 'sofia', onClick: () => closeModal() },
    ];
    openModal({ title: 'RP2040 USB 연결 상태', bodyEl: wrap, actions });
  }

  async function openFlashModal(customUf2Path = null) {
    const st = await refreshStatus(false);
    const uf2File = customUf2Path || st.uf2_path;
    const hasUf2 = customUf2Path ? true : !!st.uf2_ready;

    const wrap = document.createElement('div');
    wrap.className = 'rp2040-modal';

    const msgBox = document.createElement('div');
    msgBox.className = `rp2040-banner status-${st.status || 'disconnected'}`;
    if (!hasUf2) {
      msgBox.textContent = '내장된 sofia-rp2040.uf2 파일이 없습니다. [UF2 파일 선택]을 누르거나 build.py --uf2로 빌드해 주세요.';
    } else if (st.status === 'bootsel') {
      msgBox.textContent = `BOOTSEL 드라이브(${st.drive})가 감지되었습니다. 지금 바로 Sofia 펌웨어를 저장할 수 있습니다.`;
    } else if (st.status === 'sofia') {
      msgBox.textContent = `Sofia 펌웨어가 실행 중인 보드(${st.port})가 감지되었습니다. 저장을 누르면 자동으로 BOOTSEL로 재부팅 후 새 펌웨어를 기록합니다.`;
    } else {
      msgBox.textContent = '1) RP2040의 BOOTSEL 버튼을 누른 상태에서 USB 케이블을 연결하세요.\n2) RPI-RP2 드라이브가 나타나면 [다시 확인] 또는 [펌웨어 저장]을 누르세요.';
    }
    wrap.appendChild(msgBox);

    const pathLine = document.createElement('div');
    pathLine.className = 'rp2040-path';
    pathLine.textContent = `펌웨어 파일: ${uf2File}`;
    wrap.appendChild(pathLine);

    const logEl = document.createElement('pre');
    logEl.className = 'rp2040-log';
    logEl.hidden = true;
    wrap.appendChild(logEl);

    async function doFlash() {
      logEl.hidden = false;
      logEl.textContent = '펌웨어를 RP2040에 저장하는 중입니다... (재부팅 포함 최대 10초 소요)';
      appendOutput('[rp2040] Sofia 펌웨어(.uf2) 저장 시작...\n');
      showPanel('output');
      const res = await api.flashUf2({ uf2Path: uf2File, port: st.port || null });
      logEl.textContent = res.message || (res.ok ? '저장 완료' : '저장 실패');
      appendOutput(`[rp2040] ${res.message}\n`, res.ok ? undefined : 'stderr');
      await refreshStatus(true);
    }

    openModal({
      title: 'RP2040에 Sofia 펌웨어 저장 (.uf2)',
      bodyEl: wrap,
      actions: [
        {
          label: 'UF2 파일 선택...',
          onClick: async () => {
            const picked = await api.pickUf2();
            if (picked) {
              openFlashModal(picked);
            }
          },
        },
        { label: '연결 다시 확인', onClick: () => openFlashModal(customUf2Path) },
        { label: '펌웨어 저장', primary: true, onClick: () => { if (hasUf2) doFlash(); } },
        { label: '닫기', onClick: () => closeModal() },
      ],
    });
  }

  statusBtn.addEventListener('click', () => openStatusModal());
  flashBtn.addEventListener('click', () => openFlashModal());

  // Top-level RP2040 menu
  ide.addMenu({
    id: 'rp2040',
    label: 'RP2040',
    items: () => [
      { id: 'rp2040.status', label: 'USB 연결 상태 확인...', action: () => openStatusModal() },
      { id: 'rp2040.flash', label: 'Sofia 펌웨어 저장 (.uf2)...', action: () => openFlashModal() },
      { sep: true },
      {
        id: 'rp2040.stop',
        label: '보드 실행 중단 (STOP)',
        action: async () => {
          const r = await api.stop(lastStatus && lastStatus.port);
          appendOutput(`[rp2040] ${r.message || (r.ok ? '중단됨' : '중단 실패')}\n`, r.ok ? undefined : 'stderr');
          showPanel('output');
        },
      },
      {
        id: 'rp2040.erase',
        label: 'Flash 슬롯 초기화',
        action: async () => {
          const r = await api.erase(lastStatus && lastStatus.port);
          appendOutput(`[rp2040] ${r.message || (r.ok ? '초기화 완료' : '초기화 실패')}\n`, r.ok ? undefined : 'stderr');
          showPanel('output');
        },
      },
    ],
  }, 'examples');

  ide.addProjectTemplate({ id: 'rp2040', label: 'RP2040 보드 (main.sf + config.sf)', example: 'my-pico' });
  ide.addRunNote('rp2040', '(RP2040 보드 Flash에 .sfc 업로드 및 실행 중. Shift+F5로 중단한다)\n');

  // Initial silent USB check after IDE finishes booting
  setTimeout(() => { refreshStatus(true); }, 600);

  Object.assign(ide.testHooks, {
    rp2040Refresh: refreshStatus,
    rp2040Status: () => lastStatus,
    rp2040OpenStatus: openStatusModal,
    rp2040OpenFlash: openFlashModal,
  });
}

window.SofiaIde.register({ id: 'rp2040', name: 'RP2040', setup: setupRp2040 });
