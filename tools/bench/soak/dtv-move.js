// one window moved as often as the window server takes it, for `seconds`: what a frame costs, the same way each time
ObjC.import('AppKit'); ObjC.import('QuartzCore');
function run(argv) {
  const seconds = argv.length ? Number(argv[0]) : 20, app = $.NSApplication.sharedApplication;
  app.setActivationPolicy(1);
  const w = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer($.NSMakeRect(200, 250, 640, 480), 15, 2, false);
  w.title = 'dtv'; w.makeKeyAndOrderFront(null); w.orderFrontRegardless;
  const t0 = $.NSDate.date; let n = 0, t = 0;
  while ((t = -t0.timeIntervalSinceNow) < seconds) {
    w.setFrameOrigin($.NSMakePoint(200 + 600 * (0.5 - 0.5 * Math.cos(t * 1.5)), 250 + 100 * Math.sin(t * 2)));
    $.CATransaction.flush; n++;
    $.NSRunLoop.currentRunLoop.runModeBeforeDate('kCFRunLoopDefaultMode', $.NSDate.dateWithTimeIntervalSinceNow(0.01));
  }
  w.close;
  return n + ' moves in ' + t.toFixed(1) + ' s';
}
