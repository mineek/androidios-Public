#import <UIKit/UIKit.h>
// Lets the user choose a file. Also works if the app was signed with another identifier than the one it is
// installed with, as sideloading tools do: iOS then shows the files, but they cannot be tapped.
UIDocumentPickerViewController *file_picker(id<UIDocumentPickerDelegate> delegate);
// What it returns are copies, to be deleted after use. Other files are left alone.
void file_picker_done(NSURL *file);
