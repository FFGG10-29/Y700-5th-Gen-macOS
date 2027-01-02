// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurOskSettings.h: Liquid Glass TouchKeys Keyboard & Offline Voice Settings Panel
// for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur) running macOS 27.3.
//
// Lazily instantiated on demand from Control Center or the keyboard long-press menu
// and cleanly destroyed (nil) on close -> 0.0% idle CPU.
#pragma once

#import <AVFoundation/AVFoundation.h>
#import "BaldurGlassCommon.h"
#import "touchkeys/BaldurKeys.h"

@interface BaldurOskSettingsController : NSObject <NSWindowDelegate>
@property (nonatomic, copy) BOOL (^queryAutoPopup)(void);
@property (nonatomic, copy) void (^onSetAutoPopup)(BOOL enabled);
@property (nonatomic, copy) BOOL (^queryHideOnExternalKbd)(void);
@property (nonatomic, copy) void (^onSetHideOnExternalKbd)(BOOL enabled);
@property (nonatomic, copy) void (^onLayoutOrModeChanged)(void);
@property (nonatomic, copy) void (^onShowKeyboardTest)(void);
@property (nonatomic, copy) void (^onRequestGrantMicTcc)(void);
- (void)show;
- (void)close;
- (void)refreshState;
@end

@implementation BaldurOskSettingsController {
    NSPanel *_win;
    NSVisualEffectView *_glass;
    NSView *_container;

    NSSegmentedControl *_layoutSeg;
    NSSegmentedControl *_dockSeg;
    NSSlider *_scaleSlider;
    NSTextField *_scaleValLbl;

    NSSwitch *_autoPopupSwitch;
    NSSwitch *_extKbdHideSwitch;
    NSSwitch *_voiceSwitch;

    NSTextField *_modelStatusLbl;
    NSButton *_installModelBtn;
    NSButton *_uninstallModelBtn;

    NSTextField *_micStatusLbl;
    NSButton *_grantMicBtn;
    NSTextField *_footerHintLbl;
}

- (NSTextField *)makeLabel:(NSString *)text size:(CGFloat)pt weight:(NSFontWeight)w alpha:(CGFloat)a frame:(NSRect)r {
    NSTextField *tf = [NSTextField labelWithString:text];
    tf.frame = r;
    tf.font = [NSFont systemFontOfSize:pt weight:w];
    tf.textColor = [NSColor colorWithWhite:1.0 alpha:a];
    tf.backgroundColor = [NSColor clearColor];
    tf.bordered = NO;
    tf.editable = NO;
    return tf;
}

- (NSView *)makeDividerAtY:(CGFloat)y width:(CGFloat)w {
    NSView *line = [[NSView alloc] initWithFrame:NSMakeRect(18.0, y, w - 36.0, 1.0)];
    line.wantsLayer = YES;
    line.layer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.12].CGColor;
    return line;
}

- (void)refreshState {
    if (!_win) return;

    BOOL chinese = baldurKeysChinese() ? YES : NO;
    BOOL nine = baldurKeysNine() ? YES : NO;
    BOOL floating = baldurKeysFloating() ? YES : NO;

    _layoutSeg.selectedSegment = !chinese ? 2 : (nine ? 1 : 0);
    _dockSeg.selectedSegment = (!nine && !floating) ? 1 : 0;

    double minS = 0.5, maxS = 1.3;
    double curS = baldurKeysScale(&minS, &maxS);
    _scaleSlider.minValue = minS;
    _scaleSlider.maxValue = maxS;
    _scaleSlider.doubleValue = curS;
    _scaleValLbl.stringValue = [NSString stringWithFormat:@"%d%%", (int)llround(curS * 100.0)];

    if (self.queryAutoPopup) {
        _autoPopupSwitch.state = self.queryAutoPopup() ? NSControlStateValueOn : NSControlStateValueOff;
    }
    if (self.queryHideOnExternalKbd) {
        _extKbdHideSwitch.state = self.queryHideOnExternalKbd() ? NSControlStateValueOn : NSControlStateValueOff;
    }
    _voiceSwitch.state = baldurKeysVoicePrefEnabled() ? NSControlStateValueOn : NSControlStateValueOff;

    NSString *modelDir = baldurVoiceModelFolder();
    if (modelDir.length > 0) {
        _modelStatusLbl.textColor = [NSColor colorWithSRGBRed:0.32 green:0.88 blue:0.52 alpha:0.96];
        _modelStatusLbl.stringValue = [NSString stringWithFormat:@"已安装 SenseVoice int8（%@）", modelDir];
        _installModelBtn.title = @"重新下载";
        _uninstallModelBtn.enabled = YES;
    } else {
        _modelStatusLbl.textColor = [NSColor colorWithWhite:1.0 alpha:0.72];
        _modelStatusLbl.stringValue = @"未安装（约 228 MB，下载后自动启用「按住说」）";
        _installModelBtn.title = @"下载模型";
        _uninstallModelBtn.enabled = NO;
    }

    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (auth == AVAuthorizationStatusAuthorized) {
        _micStatusLbl.textColor = [NSColor colorWithSRGBRed:0.32 green:0.88 blue:0.52 alpha:0.96];
        _micStatusLbl.stringValue = @"已授权（离线语音可直接使用）";
        _grantMicBtn.title = @"重新同步 TCC";
    } else if (auth == AVAuthorizationStatusNotDetermined) {
        _micStatusLbl.textColor = [NSColor colorWithSRGBRed:1.0 green:0.82 blue:0.36 alpha:0.96];
        _micStatusLbl.stringValue = @"未请求（点击右侧按钮授权）";
        _grantMicBtn.title = @"授权麦克风";
    } else {
        _micStatusLbl.textColor = [NSColor colorWithSRGBRed:1.0 green:0.46 blue:0.42 alpha:0.96];
        _micStatusLbl.stringValue = @"未授权（可一键写入用户级 TCC 并刷新）";
        _grantMicBtn.title = @"一键修复权限";
    }
}

- (void)show {
    if (_win) {
        [NSApp activateIgnoringOtherApps:YES];
        [_win makeKeyAndOrderFront:nil];
        [self refreshState];
        return;
    }

    NSScreen *scr = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
    CGFloat w = MIN(428.0, vf.size.width - 24.0);
    CGFloat h = MIN(564.0, vf.size.height - 36.0);
    NSRect f = NSMakeRect(round(vf.origin.x + (vf.size.width - w) * 0.5),
                          round(vf.origin.y + (vf.size.height - h) * 0.5), w, h);

    NSVisualEffectView *g = nil;
    _win = baldurMakeGlassPanel(f, 22.0, YES, &g);
    _win.delegate = self;
    _win.level = NSPopUpMenuWindowLevel + 2;
    _glass = g;
    _glass.state = NSVisualEffectStateActive;

    NSView *cv = [[NSView alloc] initWithFrame:g.bounds];
    cv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    cv.wantsLayer = YES;
    cv.layer.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.14 alpha:0.86].CGColor;
    [g addSubview:cv];
    _container = cv;

    CGFloat topY = h - 38.0;
    [cv addSubview:[self makeLabel:@"TouchKeys 键盘与语音设置" size:16.0 weight:NSFontWeightSemibold alpha:0.98
                             frame:NSMakeRect(18, topY, 270, 24)]];

    NSButton *closeBtn = [NSButton buttonWithTitle:@"完成" target:self action:@selector(close)];
    closeBtn.bezelStyle = NSBezelStyleRounded;
    closeBtn.frame = NSMakeRect(w - 78, topY - 2, 60, 26);
    [cv addSubview:closeBtn];

    // Section 1: Keyboard Layout & Geometry
    CGFloat rowY = topY - 38.0;
    [cv addSubview:[self makeLabel:@"默认键盘布局" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY + 2, 110, 20)]];
    _layoutSeg = [NSSegmentedControl segmentedControlWithLabels:@[ @"拼音 26键", @"拼音 九宫格", @"English" ]
                                                   trackingMode:NSSegmentSwitchTrackingSelectOne
                                                         target:self
                                                         action:@selector(layoutChanged:)];
    _layoutSeg.frame = NSMakeRect(w - 266, rowY, 248, 24);
    [cv addSubview:_layoutSeg];

    rowY -= 36.0;
    [cv addSubview:[self makeLabel:@"26 键显示形态" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY + 2, 110, 20)]];
    _dockSeg = [NSSegmentedControl segmentedControlWithLabels:@[ @"悬浮键盘", @"底部停靠" ]
                                                 trackingMode:NSSegmentSwitchTrackingSelectOne
                                                       target:self
                                                       action:@selector(dockModeChanged:)];
    _dockSeg.frame = NSMakeRect(w - 204, rowY, 186, 24);
    [cv addSubview:_dockSeg];

    rowY -= 38.0;
    [cv addSubview:[self makeLabel:@"当前布局缩放" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY + 2, 92, 20)]];
    _scaleSlider = [NSSlider sliderWithValue:0.84 minValue:0.5 maxValue:1.3 target:self action:@selector(scaleChanged:)];
    _scaleSlider.continuous = YES;
    _scaleSlider.frame = NSMakeRect(114, rowY + 2, w - 252, 20);
    [cv addSubview:_scaleSlider];

    _scaleValLbl = [self makeLabel:@"84%" size:12.0 weight:NSFontWeightMedium alpha:0.82
                             frame:NSMakeRect(w - 134, rowY + 2, 42, 20)];
    _scaleValLbl.alignment = NSTextAlignmentRight;
    [cv addSubview:_scaleValLbl];

    NSButton *resetGeoBtn = [NSButton buttonWithTitle:@"重置" target:self action:@selector(resetGeometryAction:)];
    resetGeoBtn.bezelStyle = NSBezelStyleRounded;
    resetGeoBtn.frame = NSMakeRect(w - 84, rowY - 1, 66, 26);
    [cv addSubview:resetGeoBtn];

    rowY -= 16.0;
    [cv addSubview:[self makeDividerAtY:rowY width:w]];

    // Section 2: Behavior & External Keyboard
    rowY -= 34.0;
    [cv addSubview:[self makeLabel:@"点击输入框自动弹出键盘" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY, 260, 20)]];
    _autoPopupSwitch = [[NSSwitch alloc] initWithFrame:NSMakeRect(w - 60, rowY - 2, 42, 24)];
    _autoPopupSwitch.target = self;
    _autoPopupSwitch.action = @selector(toggleAutoPopup:);
    [cv addSubview:_autoPopupSwitch];

    rowY -= 34.0;
    [cv addSubview:[self makeLabel:@"连接外接物理键盘时自动隐藏" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY, 260, 20)]];
    _extKbdHideSwitch = [[NSSwitch alloc] initWithFrame:NSMakeRect(w - 60, rowY - 2, 42, 24)];
    _extKbdHideSwitch.target = self;
    _extKbdHideSwitch.action = @selector(toggleExtKbdHide:);
    [cv addSubview:_extKbdHideSwitch];

    rowY -= 34.0;
    [cv addSubview:[self makeLabel:@"启用离线语音输入（「按住说」）" size:13.0 weight:NSFontWeightMedium alpha:0.92
                             frame:NSMakeRect(18, rowY, 260, 20)]];
    _voiceSwitch = [[NSSwitch alloc] initWithFrame:NSMakeRect(w - 60, rowY - 2, 42, 24)];
    _voiceSwitch.target = self;
    _voiceSwitch.action = @selector(toggleVoice:);
    [cv addSubview:_voiceSwitch];

    rowY -= 16.0;
    [cv addSubview:[self makeDividerAtY:rowY width:w]];

    // Section 3: Offline Voice Model Management
    rowY -= 26.0;
    [cv addSubview:[self makeLabel:@"离线语音模型（SenseVoice int8）" size:13.0 weight:NSFontWeightSemibold alpha:0.95
                             frame:NSMakeRect(18, rowY, w - 36, 20)]];
    rowY -= 22.0;
    _modelStatusLbl = [self makeLabel:@"" size:11.5 weight:NSFontWeightRegular alpha:0.78
                                frame:NSMakeRect(18, rowY, w - 36, 18)];
    _modelStatusLbl.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [cv addSubview:_modelStatusLbl];

    rowY -= 34.0;
    _installModelBtn = [NSButton buttonWithTitle:@"下载模型" target:self action:@selector(installModelAction:)];
    _installModelBtn.bezelStyle = NSBezelStyleRounded;
    _installModelBtn.frame = NSMakeRect(18, rowY, 106, 26);
    [cv addSubview:_installModelBtn];

    _uninstallModelBtn = [NSButton buttonWithTitle:@"卸载模型" target:self action:@selector(uninstallModelAction:)];
    _uninstallModelBtn.bezelStyle = NSBezelStyleRounded;
    _uninstallModelBtn.frame = NSMakeRect(132, rowY, 92, 26);
    [cv addSubview:_uninstallModelBtn];

    NSButton *refreshBtn = [NSButton buttonWithTitle:@"刷新状态" target:self action:@selector(refreshAction:)];
    refreshBtn.bezelStyle = NSBezelStyleRounded;
    refreshBtn.frame = NSMakeRect(w - 104, rowY, 86, 26);
    [cv addSubview:refreshBtn];

    rowY -= 16.0;
    [cv addSubview:[self makeDividerAtY:rowY width:w]];

    // Section 4: Microphone TCC Permission
    rowY -= 26.0;
    [cv addSubview:[self makeLabel:@"麦克风权限（macOS 隐私与安全性）" size:13.0 weight:NSFontWeightSemibold alpha:0.95
                             frame:NSMakeRect(18, rowY, w - 36, 20)]];
    rowY -= 22.0;
    _micStatusLbl = [self makeLabel:@"" size:11.5 weight:NSFontWeightRegular alpha:0.84
                              frame:NSMakeRect(18, rowY, w - 36, 18)];
    [cv addSubview:_micStatusLbl];

    rowY -= 34.0;
    _grantMicBtn = [NSButton buttonWithTitle:@"一键修复权限" target:self action:@selector(grantMicAction:)];
    _grantMicBtn.bezelStyle = NSBezelStyleRounded;
    _grantMicBtn.frame = NSMakeRect(18, rowY, 124, 26);
    [cv addSubview:_grantMicBtn];

    NSButton *openSysMicBtn = [NSButton buttonWithTitle:@"打开系统设置" target:self action:@selector(openSystemMicAction:)];
    openSysMicBtn.bezelStyle = NSBezelStyleRounded;
    openSysMicBtn.frame = NSMakeRect(150, rowY, 114, 26);
    [cv addSubview:openSysMicBtn];

    // Footer hint + Test Keyboard button
    _footerHintLbl = [self makeLabel:@"提示：在键盘上长按「中/英」或拖曳底边/底角也可随时调整布局与大小"
                                size:11.0 weight:NSFontWeightRegular alpha:0.65
                               frame:NSMakeRect(18, 52.0, w - 36.0, 20.0)];
    _footerHintLbl.alignment = NSTextAlignmentCenter;
    [cv addSubview:_footerHintLbl];

    NSButton *testBtn = [NSButton buttonWithTitle:@"立即展开键盘测试" target:self action:@selector(showKeyboardAction:)];
    testBtn.bezelStyle = NSBezelStyleRounded;
    testBtn.frame = NSMakeRect(round((w - 168.0) * 0.5), 16.0, 168.0, 28.0);
    [cv addSubview:testBtn];

    [self refreshState];
    [NSApp activateIgnoringOtherApps:YES];
    [_win makeKeyAndOrderFront:nil];
}

- (void)layoutChanged:(NSSegmentedControl *)seg {
    NSInteger idx = seg.selectedSegment;
    if (idx == 0) {
        baldurKeysLayout(true, false);
    } else if (idx == 1) {
        baldurKeysLayout(true, true);
    } else {
        baldurKeysLayout(false, false);
    }
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
}

- (void)dockModeChanged:(NSSegmentedControl *)seg {
    BOOL wantDocked = (seg.selectedSegment == 1);
    if (wantDocked && baldurKeysNine()) {
        baldurKeysLayout(baldurKeysChinese(), false);
    }
    baldurKeysFloat(!wantDocked);
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
}

- (void)scaleChanged:(NSSlider *)slider {
    double val = slider.doubleValue;
    baldurKeysSetScale(val);
    _scaleValLbl.stringValue = [NSString stringWithFormat:@"%d%%", (int)llround(val * 100.0)];
}

- (void)resetGeometryAction:(id)sender {
    (void)sender;
    baldurKeysResetGeometry();
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
    _footerHintLbl.stringValue = @"已将键盘缩放与悬浮位置恢复为默认";
}

- (void)toggleAutoPopup:(NSSwitch *)sw {
    if (self.onSetAutoPopup) self.onSetAutoPopup(sw.state == NSControlStateValueOn);
    [self refreshState];
}

- (void)toggleExtKbdHide:(NSSwitch *)sw {
    if (self.onSetHideOnExternalKbd) self.onSetHideOnExternalKbd(sw.state == NSControlStateValueOn);
    [self refreshState];
}

- (void)toggleVoice:(NSSwitch *)sw {
    BOOL on = (sw.state == NSControlStateValueOn);
    if (on && !baldurVoiceModelAvailable()) {
        baldurKeysSetVoicePrefEnabled(true);
        baldurPromptInstallVoiceModel();
        [self refreshState];
        return;
    }
    baldurKeysSetVoicePrefEnabled(on);
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
}

- (void)installModelAction:(id)sender {
    (void)sender;
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    t.arguments = @[
        @"-e",
        @"tell application \"Terminal\" to do script \"/opt/baldur/bin/baldur-voice-model install\"",
        @"-e",
        @"tell application \"Terminal\" to activate",
    ];
    [t launchAndReturnError:nil];
    _footerHintLbl.stringValue = @"已在终端启动模型下载，完成后点击「刷新状态」即可生效";
}

- (void)uninstallModelAction:(id)sender {
    (void)sender;
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"卸载离线语音模型？";
    alert.informativeText = @"将移除已下载的 SenseVoice int8 模型文件（约 228 MB）。之后可随时在此重新下载。";
    [alert addButtonWithTitle:@"卸载"];
    [alert addButtonWithTitle:@"取消"];
    alert.window.level = NSPopUpMenuWindowLevel + 4;
    if ([alert runModal] != NSAlertFirstButtonReturn) return;

    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/opt/baldur/bin/baldur-voice-model"];
    t.arguments = @[ @"uninstall" ];
    if ([t launchAndReturnError:nil]) [t waitUntilExit];
    baldurKeysRefreshVoice();
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
    _footerHintLbl.stringValue = @"已卸载离线语音模型";
}

- (void)refreshAction:(id)sender {
    (void)sender;
    baldurKeysRefreshVoice();
    if (self.onLayoutOrModeChanged) self.onLayoutOrModeChanged();
    [self refreshState];
    _footerHintLbl.stringValue = @"已刷新语音模型与麦克风权限状态";
}

- (void)grantMicAction:(id)sender {
    (void)sender;
    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (self.onRequestGrantMicTcc) {
        self.onRequestGrantMicTcc();
    }
    __weak typeof(self) weakSelf = self;
    if (auth == AVAuthorizationStatusNotDetermined) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            (void)granted;
            dispatch_async(dispatch_get_main_queue(), ^{
                baldurKeysRefreshVoice();
                [weakSelf refreshState];
            });
        }];
    }
    _footerHintLbl.stringValue = @"已请求写入用户级 TCC 麦克风授权并重载 tccd…";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(800 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        baldurKeysRefreshVoice();
        [weakSelf refreshState];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1800 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        BaldurOskSettingsController *s = weakSelf;
        if (!s || !s->_win) return;
        baldurKeysRefreshVoice();
        [s refreshState];
        if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusAuthorized) {
            s->_footerHintLbl.stringValue = @"麦克风权限已就绪，可直接展开键盘使用离线语音";
        } else {
            s->_footerHintLbl.stringValue = @"TCC 已写入；如仍显示未授权，请打开系统设置勾选或重新登录";
        }
    });
}

- (void)openSystemMicAction:(id)sender {
    (void)sender;
    NSURL *u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone"];
    if (u) [[NSWorkspace sharedWorkspace] openURL:u];
}

- (void)showKeyboardAction:(id)sender {
    (void)sender;
    if (self.onShowKeyboardTest) self.onShowKeyboardTest();
}

- (void)close {
    if (!_win) return;
    _glass.state = NSVisualEffectStateInactive;
    [_win orderOut:nil];
    _win.delegate = nil;
    _layoutSeg = nil;
    _dockSeg = nil;
    _scaleSlider = nil;
    _scaleValLbl = nil;
    _autoPopupSwitch = nil;
    _extKbdHideSwitch = nil;
    _voiceSwitch = nil;
    _modelStatusLbl = nil;
    _installModelBtn = nil;
    _uninstallModelBtn = nil;
    _micStatusLbl = nil;
    _grantMicBtn = nil;
    _footerHintLbl = nil;
    _container = nil;
    _glass = nil;
    _win = nil;
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    [self close];
}
@end
