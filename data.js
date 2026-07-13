var dbusService = "com.github.CluelessCatBurger.WlShimeji.KWinSupport";
var dbusPath = "/";
var dbusInterface = "com.github.CluelessCatBurger.WlShimeji.KWinSupport.iface";

var topmost = null;
var windowConnections = [];

function curPosChanged() {
  try {
    callDBus(dbusService, dbusPath, dbusInterface, "cursor", workspace.cursorPos.x, workspace.cursorPos.y, function() {});
  } catch (error) {
  }
}

function sendInactiveIe() {
  try {
    callDBus(dbusService, dbusPath, dbusInterface, "active_ie", "", false, 0, 0, 0, 0, function() {});
  } catch (error) {
  }
}

function sendWindowMovedHint() {
  try {
    callDBus(dbusService, dbusPath, dbusInterface, "window_moved_hint", function() {});
  } catch (error) {
  }
}

function isOnCurrentDesktop(win) {
  if (win.desktops.length === 0) return true;
  return win.desktops.indexOf(workspace.currentDesktop) !== -1;
}

function isInteractiveWindow(win) {
  return win.layer === 2 && !win.minimized && !win.deleted && isOnCurrentDesktop(win);
}

function activeIeChanged() {
  var previousTopmost = topmost;
  var previousWasActive = false;
  var windows;
  var win = null;
  var order = -1;

  if (previousTopmost !== null) {
    try {
      previousWasActive = !previousTopmost.fullScreen;
    } catch (error) {
    }
  }

  try {
    windows = workspace.stackingOrder;
  } catch (error) {
    topmost = null;
    sendInactiveIe();
    return;
  }

  for (var i = 0; i < windows.length; i++) {
    try {
      var candidate = windows[i];
      if (!isInteractiveWindow(candidate)) continue;
      if (candidate.stackingOrder > order) {
        order = candidate.stackingOrder;
        win = candidate;
      }
    } catch (error) {
    }
  }

  if (previousTopmost !== win && previousTopmost !== null && previousWasActive) {
    sendWindowMovedHint();
  }
  topmost = win;

  if (win === null) {
    sendInactiveIe();
    return;
  }

  try {
    if (win.fullScreen) {
      sendInactiveIe();
      return;
    }

    var geometry = win.frameGeometry;
    var x = Math.floor(geometry.x);
    var y = Math.floor(geometry.y);
    var width = Math.floor(geometry.width);
    var height = Math.floor(geometry.height);

    callDBus(dbusService, dbusPath, dbusInterface, "active_ie", win.internalId.toString(), true, x, y, width, height, function() {});
  } catch (error) {
    topmost = null;
    sendInactiveIe();
  }
}

function findWindowConnection(win) {
  for (var i = 0; i < windowConnections.length; i++) {
    if (windowConnections[i].window === win) return i;
  }
  return -1;
}

function connectWindowSignal(record, signalName, handler) {
  try {
    var signal = record.window[signalName];
    if (signal === undefined || signal === null || typeof signal.connect !== "function") {
      return false;
    }
    signal.connect(handler);
    record.connections.push({ signal: signal, handler: handler });
    return true;
  } catch (error) {
    return false;
  }
}

function attachWindow(win) {
  if (win === null || win === undefined || findWindowConnection(win) !== -1) return;

  var record = { window: win, connections: [] };
  windowConnections.push(record);

  if (!connectWindowSignal(record, "frameGeometryChanged", activeIeChanged)) {
    connectWindowSignal(record, "visibleGeometryChanged", activeIeChanged);
  }
  connectWindowSignal(record, "stackingOrderChanged", activeIeChanged);
  connectWindowSignal(record, "minimizedChanged", activeIeChanged);
  connectWindowSignal(record, "fullScreenChanged", activeIeChanged);
  connectWindowSignal(record, "activeChanged", activeIeChanged);
  connectWindowSignal(record, "desktopsChanged", activeIeChanged);
  connectWindowSignal(record, "closed", activeIeChanged);

  var interactiveMoveChanged = function() {
    if (win === topmost) sendWindowMovedHint();
  };
  connectWindowSignal(record, "interactiveMoveResizeStarted", interactiveMoveChanged);
  connectWindowSignal(record, "interactiveMoveResizeStepped", interactiveMoveChanged);
  connectWindowSignal(record, "interactiveMoveResizeFinished", interactiveMoveChanged);
}

function detachWindow(win) {
  var index = findWindowConnection(win);
  if (index === -1) return;

  var record = windowConnections[index];
  for (var i = 0; i < record.connections.length; i++) {
    try {
      record.connections[i].signal.disconnect(record.connections[i].handler);
    } catch (error) {
    }
  }
  windowConnections.splice(index, 1);
}

function connectWorkspaceSignal(signalName, handler) {
  try {
    var signal = workspace[signalName];
    if (signal !== undefined && signal !== null && typeof signal.connect === "function") {
      signal.connect(handler);
    }
  } catch (error) {
  }
}

connectWorkspaceSignal("cursorPosChanged", curPosChanged);
connectWorkspaceSignal("windowAdded", function(win) {
  attachWindow(win);
  activeIeChanged();
});
connectWorkspaceSignal("windowRemoved", function(win) {
  if (win === topmost) {
    sendWindowMovedHint();
    topmost = null;
  }
  detachWindow(win);
  activeIeChanged();
});
connectWorkspaceSignal("currentDesktopChanged", activeIeChanged);
connectWorkspaceSignal("windowActivated", activeIeChanged);

try {
  var initialWindows = workspace.stackingOrder;
  for (var i = 0; i < initialWindows.length; i++) {
    attachWindow(initialWindows[i]);
  }
} catch (error) {
}

curPosChanged();
activeIeChanged();
