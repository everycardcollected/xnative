// Only the launcher writes the slot list, and each slot has its own save folder.
#ifndef XN_SLOT_H
#define XN_SLOT_H
#import <Foundation/Foundation.h>

@interface XlSlot : NSObject
@property(nonatomic) int number;                 // stays with it; the name may change
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *folder;     // project-relative path
@property(nonatomic, copy) NSString *path;       // the same, absolute
@property(nonatomic) BOOL missing;               // the folder is gone: said, never made again
@property(nonatomic) BOOL fresh;                 // nothing saved yet: the game begins at the beginning
@property(nonatomic, copy) NSDate *played;       // the newest save, nil when fresh
@property(nonatomic, copy) NSString *place;      // the mission the newest save is named after, or nil
@end

// Without a file: the folders that are there (t_drive "Slot 1", t_drive_newgame "Slot 2"). *chosen: the one played last, nil only when there is none.
// A file with a line that isn't understood is an error and is never written over. nil: *error says why.
NSArray<XlSlot *> *xlSlots(NSString *root, XlSlot **chosen, NSString **error);
BOOL xlChooseSlot(NSString *root, int number, NSString **error);
// An empty name: "Slot N". A name can't be a number or that of another slot.
BOOL xlRenameSlot(NSString *root, int number, NSString *name, NSString **error);
XlSlot *xlNewSlot(NSString *root, NSString *name, NSString **error);   // a new, empty folder with the game's options of the chosen slot; it becomes the chosen one

// Check whether the path is inside a player folder, including aliases and links.
BOOL xlPlayersFolder(NSString *root, NSString *path);
// Use the same absolute save path for the game, lock and backup.
NSString *xlSlotDrive(NSString *root, NSString *path);

// Check the folder, lock and backups before starting.
BOOL xlSlotReady(NSString *root, NSString *path, NSString **error);
// Keep the slot locked until the game exits.
// held (may be NULL): the open lock, -1 for nobody's slot. Whoever lives on because the game did not start closes it: flock refuses the same process, too.
BOOL xlSlotHold(NSString *root, NSString *path, int *held, NSString **error);
int xlSlotMain(int argc, char **argv);   // --slot [number or name]: its folder, "fresh" or "goes on", its name, a line each
#endif
