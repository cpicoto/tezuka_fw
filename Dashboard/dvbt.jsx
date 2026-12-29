// dvbt.jsx — DVB-T pages, shown in place of the DATV Controller on images
// built with the "dvbt" dashboard feature (the *_dvbt board variants, whose
// FPGA carries the DVB-T 2K RX/TX cores instead of DVB-S2).
//
// Each page embeds the board's own DVB-T web UI, which package/dvbt installs
// under /root/DVB-T and maia-httpd serves next to this dashboard. The pages
// talk to dvbt_rx_daemon (:8088) and dvbt_tx_daemon (:8089) themselves.
//
// The DVB-T pages and their Dashboard integration are by Wade, W7ITL (ne0phaze),
// from ne0phaze/tezuka_fw dvbt-fork; see app/dvbt/CREDITS.md.

// The board serves the pages without a cache instruction, so a browser may show the copy it had before a
// firmware update. One stamp per load of the dashboard fetches them fresh, and once only.
const DVBT_PAGE_STAMP = Date.now().toString(36);

function DvbtFrame({ src, title, allow }) {
  return (
    <div className="page">
      <iframe src={`${src}&v=${DVBT_PAGE_STAMP}`} title={title} className="dvbt-frame" allow={allow} />
    </div>
  );
}

function DvbtRxPage() {
  return <DvbtFrame src="/DVB-T/index.html?embed=1" title="DVB-T Receiver" />;
}

function DvbtTxPage() {
  return <DvbtFrame src="/DVB-T/tx.html?embed=1" title="DVB-T Transmitter" />;
}

function DvbtWebcamPage() {
  return <DvbtFrame src="/DVB-T/webcam.html?embed=1" title="DVB-T Webcam" allow="camera; microphone; autoplay" />;
}

// Repeater: receives on one channel and retransmits the received program, with the DVB tables this
// board builds, on another (app/dvbt/web/repeater.html). The embedded page also holds the operating
// mode (repeater / netmode), the service name, the aux stream / test card and the default audio PID
// (dvbt_tx_daemon /api/repeater/*, doc/dvbt_repeater.md).
function DvbtRepeaterPage() {
  return <DvbtFrame src="/DVB-T/repeater.html?embed=1" title="DVB-T Repeater" allow="autoplay" />;
}

Object.assign(window, { DvbtRxPage, DvbtTxPage, DvbtWebcamPage, DvbtRepeaterPage });
