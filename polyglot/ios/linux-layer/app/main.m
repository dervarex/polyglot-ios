// lxl iPad test app: runs app/tests.c on launch and shows the report, with buttons to copy it and run again.
// Every line also goes to Documents/lxl-report.txt as it is written, so a launch that ends the app still
// leaves its report; the next launch shows it first.
#import <UIKit/UIKit.h>
#include <fcntl.h>
#include <unistd.h>
#include "tests.h"

static NSString *Docs(void) {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

@interface TestVC : UIViewController
@property(strong) UITextView *text;
@property(strong) NSMutableString *log;
@property(strong) UILabel *status;
@property BOOL running;
@property BOOL started;
- (void)append:(NSString *)line;
@end

static TestVC *gVC;
static int gReportFd = -1;

static void SayLine(const char *line) {
    if (gReportFd >= 0) {
        (void)!write(gReportFd, line, strlen(line));
        (void)!write(gReportFd, "\n", 1);
        fsync(gReportFd);
    }
    NSString *s = [NSString stringWithUTF8String:line] ?: @"(line not UTF-8)";
    dispatch_async(dispatch_get_main_queue(), ^{ [gVC append:s]; });
}

@implementation TestVC

- (void)viewDidLoad {
    [super viewDidLoad];
    gVC = self;
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    self.log = [NSMutableString new];

    UIButton *(^button)(NSString *, SEL) = ^UIButton *(NSString *title, SEL action) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        UIButtonConfiguration *c = [UIButtonConfiguration filledButtonConfiguration];
        c.title = title;
        b.configuration = c;
        [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
        return b;
    };
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[
        button(@"Copy report", @selector(copyReport)), button(@"Run again", @selector(runAgain)),
        button(@"Reset", @selector(reset))
    ]];
    row.spacing = 12;
    row.distribution = UIStackViewDistributionFillEqually;

    self.status = [UILabel new];
    self.status.font = [UIFont systemFontOfSize:14 weight:UIFontWeightMedium];
    self.status.numberOfLines = 0;
    self.status.text = @"Keep the app open and the screen on while it runs.";

    self.text = [UITextView new];
    self.text.editable = NO;
    self.text.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
    self.text.backgroundColor = UIColor.secondarySystemBackgroundColor;
    self.text.layer.cornerRadius = 8;

    UIStackView *col = [[UIStackView alloc] initWithArrangedSubviews:@[ row, self.status, self.text ]];
    col.axis = UILayoutConstraintAxisVertical;
    col.spacing = 12;
    col.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:col];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [col.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
        [col.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
        [col.topAnchor constraintEqualToAnchor:g.topAnchor constant:12],
        [col.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-12],
    ]];

    NSString *prev = [NSString stringWithContentsOfFile:[Docs() stringByAppendingPathComponent:@"lxl-report.txt"]
                                               encoding:NSUTF8StringEncoding error:nil];
    if (prev.length) [self.log appendFormat:@"---- last launch ----\n%@---- this launch ----\n", prev];
    self.text.text = self.log;
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (!self.started) {
        self.started = YES;
        [self start];
    }
}

- (void)append:(NSString *)line {
    [self.log appendString:line];
    [self.log appendString:@"\n"];
    self.text.text = self.log;
    [self.text scrollRangeToVisible:NSMakeRange(self.log.length, 0)];
}

- (void)start {
    if (self.running) return;
    self.running = YES;
    UIApplication.sharedApplication.idleTimerDisabled = YES;   // a locked screen would suspend the run
    self.status.text = @"Running… keep the app open and the screen on.";
    NSString *docs = Docs();
    NSString *report = [docs stringByAppendingPathComponent:@"lxl-report.txt"];
    if (gReportFd >= 0) close(gReportFd);
    gReportFd = open(report.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    NSString *bundle = NSBundle.mainBundle.resourcePath;
    NSThread *t = [[NSThread alloc] initWithBlock:^{
        struct tests_env env = { bundle.fileSystemRepresentation, docs.fileSystemRepresentation, SayLine };
        tests_run(&env);
        dispatch_async(dispatch_get_main_queue(), ^{
            self.running = NO;
            UIApplication.sharedApplication.idleTimerDisabled = NO;
            self.status.text = @"Finished. Tap “Copy report” and paste it into the chat.";
        });
    }];
    t.stackSize = 16 << 20;
    [t start];
}

- (void)copyReport {
    UIPasteboard.generalPasteboard.string = self.log;
    self.status.text = @"Report copied.";
}

- (void)runAgain {
    if (self.running) return;
    [self.log appendString:@"---- run again ----\n"];
    [self start];
}

- (void)reset {
    if (self.running) return;
    tests_reset(Docs().fileSystemRepresentation);
    [self.log setString:@"(steps that ended the app before will be tried again)\n"];
    self.text.text = self.log;
    self.status.text = @"Reset. Tap “Run again”.";
}

@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) UIWindow *window;
@end

@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [TestVC new];
    [self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    return YES;
}
- (UISceneConfiguration *)application:(UIApplication *)app
    configurationForConnectingSceneSession:(UISceneSession *)session
                                   options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *c = [[UISceneConfiguration alloc] initWithName:@"Default" sessionRole:session.role];
    c.delegateClass = SceneDelegate.class;
    return c;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
