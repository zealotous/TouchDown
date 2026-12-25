//
//  HIDInterpreter.c
//  Touch Up Core
//
//  Created by Sebastian Hueber on 03.02.23.
//

#include "HIDInterpreter.h"
#include "TUCTouchInputManager-C.h"

#include <mach/mach_port.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>

#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>

#pragma mark - Per-Device State

#define kMaxTouchscreens 4

typedef struct {
    IOHIDDeviceRef          device;     // unique identity of this HID interface
    uint32_t                locationID; // shared across interfaces of the same USB device
    CFIndex                 contactCollectionCount; // how many real multitouch contacts this interface reports
    Boolean                 isActive;

    IOHIDQueueRef           queue;
    Boolean                 areElementRefsSet;
    /// The Digitizer/Touch Screen application collection (retained), found up front so input
    /// from sibling collections on the same interface — e.g. a mouse fallback — is ignored.
    IOHIDElementRef         touchscreenCollection;

    IOHIDElementRef         applicationCollectionElement;
    IOHIDElementRef         scanTimeElement;
    CFMutableArrayRef       touchCollectionElements;
    
    /**
     stores values for the touch collections: cookie -> latest value
     in hybrid mode (especially if order of touches moves) this data has to be set to last state per collection element receiving touches now
     */
    CFMutableDictionaryRef  storedInputValues;
    
    CFMutableArrayRef       contactIdentifiers;
    
    CFIndex                 contactCount;
    CFIndex                 hybridOffset;
    Boolean                 touchscreenUsesHybridMode;
} HIDDeviceState;

static HIDDeviceState gDevices[kMaxTouchscreens];
static int gDeviceCount = 0;

#pragma mark - Global variables

static void* gTouchManager;

static CFRunLoopRef gRunLoopRef;

static IOHIDManagerRef gHidManager;

static Boolean gSeizeTouchDevices = false;


#pragma mark - Device State Management


// State is keyed by the IOHIDDeviceRef, not the locationID: a combo digitizer presents
// several HID interfaces that all share one locationID, so the device ref is the only
// reliable per-interface identity.
HIDDeviceState* DeviceStateForRef(IOHIDDeviceRef device) {
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].device == device) {
            return &gDevices[i];
        }
    }
    return NULL;
}

// Returns the single interface we've accepted as *the* touchscreen for this locationID
// (the one with the most contact collections), or NULL if none is registered yet.
HIDDeviceState* RegisteredDeviceForLocationID(uint32_t locationID) {
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].locationID == locationID) {
            return &gDevices[i];
        }
    }
    return NULL;
}


HIDDeviceState* AllocateDeviceState(IOHIDDeviceRef device, uint32_t locationID) {
    if (gDeviceCount >= kMaxTouchscreens) {
        fprintf(stderr, "Maximum number of touchscreens (%d) reached.\n", kMaxTouchscreens);
        return NULL;
    }

    HIDDeviceState *state = &gDevices[gDeviceCount];
    memset(state, 0, sizeof(HIDDeviceState));

    state->device = device;
    state->locationID = locationID;
    state->isActive = TRUE;
    state->contactCount = 1;
    state->touchCollectionElements = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
    state->contactIdentifiers = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
    state->storedInputValues = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, NULL, NULL);
    
    gDeviceCount++;
    return state;
}


void DeallocateDeviceState(IOHIDDeviceRef device) {
    int index = -1;
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].device == device) {
            index = i;
            break;
        }
    }
    if (index < 0) return;
    
    HIDDeviceState *state = &gDevices[index];

    if (state->queue) {
        IOHIDQueueStop(state->queue);
        CFRelease(state->queue);
    }
    if (state->touchscreenCollection) CFRelease(state->touchscreenCollection);
    if (state->touchCollectionElements) CFRelease(state->touchCollectionElements);
    if (state->contactIdentifiers) CFRelease(state->contactIdentifiers);
    if (state->storedInputValues) CFRelease(state->storedInputValues);
    
    // move last element into gap to keep array compact
    gDeviceCount--;
    if (index < gDeviceCount) {
        gDevices[index] = gDevices[gDeviceCount];
    }
    memset(&gDevices[gDeviceCount], 0, sizeof(HIDDeviceState));
}


#pragma mark General Debug Utilities




void PrintAddress(UInt8 *ptr, UInt64 length) {
    for (int i=0; i<length; i++) {
        printf("%02x ", ptr[i]);
        if ((i+1)%8 == 0) printf("  ");
        if ((i+1)%32 == 0) printf("\n");
    }
    printf("\n");
}


void PrintInput(IOHIDValueRef inHIDValue) {
    IOHIDElementRef elem = IOHIDValueGetElement(inHIDValue);
    CFIndex page = IOHIDElementGetUsagePage(elem);
    CFIndex usage = IOHIDElementGetUsage(elem);
    CFIndex value = IOHIDValueGetIntegerValue(inHIDValue);
    
    IOHIDElementCookie cookie = IOHIDElementGetCookie(elem);
    
    char pageDescr[6]  = "(---)";
    char usageDescr[10] = "(-------)";
    
    if (page == kHIDPage_GenericDesktop) {
        strcpy(pageDescr, "(GD) ");
        if (usage == kHIDUsage_GD_X) {
            strcpy(usageDescr, "(X)      ");
        } else if (usage == kHIDUsage_GD_Y) {
            strcpy(usageDescr, "(Y)      ");
        }
        
    } else if (page == kHIDPage_Digitizer) {
        strcpy(pageDescr, "(Dig)");
        
        if (usage == kHIDUsage_Dig_TipSwitch) {
            strcpy(usageDescr, "(Tip)    ");
        } else if (usage == kHIDUsage_Dig_ContactIdentifier) {
            strcpy(usageDescr, "(Cont ID)");
        } else if (usage == kHIDUsage_Dig_ContactCount) {
            strcpy(usageDescr, "(ContCnt)");
        } else if (usage == kHIDUsage_Dig_TouchValid) {
            strcpy(usageDescr, "(IsValid)");
        } else if (usage == kHIDUsage_Dig_RelativeScanTime) {
            strcpy(usageDescr, "(ScnTime)");
        } else if (usage == kHIDUsage_Dig_Width) {
            strcpy(usageDescr, "(Width)  ");
        } else if (usage == kHIDUsage_Dig_Height) {
            strcpy(usageDescr, "(Height) ");
        } else if (usage == kHIDUsage_Dig_Azimuth) {
            strcpy(usageDescr, "(Azimuth)");
        }
    }
    
    CFIndex  lMin = IOHIDElementGetLogicalMin(elem);
    CFIndex lMax = IOHIDElementGetLogicalMax(elem);
    
    printf("%u\t| %#02lx %s\t| %#02lx %s\t|%8ld\t(%ld-%ld)\n", cookie, page, pageDescr, usage, usageDescr, value, lMin, lMax);
}





#pragma mark - Storing Values


int64_t StorageKeyForElement(IOHIDElementRef element) {
    return IOHIDElementGetCookie(element);
}



CFIndex ValueOfElement(HIDDeviceState *device, IOHIDElementRef element) {
    
    if (!element) {
        return kCFNotFound;
    }
    
    int64_t hash = StorageKeyForElement(element);
    CFNumberRef key = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &hash);
    
    if (CFDictionaryContainsKey(device->storedInputValues, key)) {
        CFIndex value;
        CFNumberRef num = CFDictionaryGetValue(device->storedInputValues, key);
        CFNumberGetValue(num, kCFNumberCFIndexType, &value);
        CFRelease(key);
        return value;
        
    }
    CFRelease(key);
    return kCFNotFound;
    
}



void StoreInputValue(HIDDeviceState *device, IOHIDValueRef hidValue) {
    
    CFIndex value = IOHIDValueGetIntegerValue(hidValue);
    IOHIDElementRef elem = IOHIDValueGetElement(hidValue);
    
    CFIndex keyValue = StorageKeyForElement(elem);
    
    CFNumberRef key = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &keyValue);
    
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberCFIndexType, &value);
    
    CFDictionarySetValue(device->storedInputValues, key, num);
    
    CFRelease(num);
    CFRelease(key);
    
    
    // special case: contact count could be zero in hybrid mode
    CFIndex page = IOHIDElementGetUsagePage(elem);
    CFIndex usage = IOHIDElementGetUsage(elem);
    
    if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_ContactCount) {
        // hybrid mode can only exist if the old value is larger than the number of collections that can be communicated at once
        CFIndex numCollections = CFArrayGetCount(device->touchCollectionElements);
        
        if (device->contactCount > numCollections && value == 0 && device->hybridOffset > 0) {
            device->touchscreenUsesHybridMode = TRUE;
            
        } else {
            device->contactCount = value;
            device->hybridOffset = 0;
        }
    }
}




/**
 We need to inspect the HID tree as a whole once to see which elements are grouped into logical groups of touch data.
 Just pass in any element of the tree, the function will walk up the tree, search for the logical groups and rememeber them in the global variables.
 */
void IdentifyElements(HIDDeviceState *device, IOHIDElementRef anyElement, Boolean printTree) {
    
    IOHIDElementRef applicationCollection = anyElement;
    IOHIDElementType type = kIOHIDElementTypeOutput;
    
    while (type != kIOHIDElementTypeCollection) {
        IOHIDElementRef next = IOHIDElementGetParent(applicationCollection);
        if (next) {
            applicationCollection = next;
            type = IOHIDElementGetType(applicationCollection);
        } else {
            break;
        }
    }
    device->applicationCollectionElement = applicationCollection;
    
    
    CFArrayRef children = IOHIDElementGetChildren(applicationCollection);
    CFIndex numChildren = CFArrayGetCount(children);
    
    if (printTree) {
        printf("# parent (type %u) has %ld children:\n", type, numChildren);
    }
    
    
    for (CFIndex i=0; i<numChildren; i++) {
        IOHIDElementRef element = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        
        CFIndex page = IOHIDElementGetUsagePage(element);
        CFIndex usage = IOHIDElementGetUsage(element);
        IOHIDElementType type =  IOHIDElementGetType(element);
        IOHIDElementCollectionType collectionType = IOHIDElementGetCollectionType(element);
        
        if (type == kIOHIDElementTypeCollection && collectionType == kIOHIDElementCollectionTypeLogical) {
            CFArrayAppendValue(device->touchCollectionElements, element);
            
            if (printTree) {
                printf(" > Logical collection %ld\n", i);
                CFArrayRef grandchildren = IOHIDElementGetChildren(element);
                for( CFIndex j=0; j<CFArrayGetCount(grandchildren); j++) {
                    IOHIDElementRef gch = (IOHIDElementRef)CFArrayGetValueAtIndex(grandchildren, j);
                    CFIndex page = IOHIDElementGetUsagePage(gch);
                    CFIndex usage = IOHIDElementGetUsage(gch);
                    CFIndex cookie= IOHIDElementGetCookie(gch);
                    
                    printf("    > %#02lx %#02lx  [%ld]\n", page, usage, cookie);
                }
            }
            
        } // logical collection
        
        else if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_ContactCount) {
            if (printTree) {
                printf(" > Contact Count\n");
            }
        }
        
        else if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_RelativeScanTime) {
            device->scanTimeElement = element;
            if (printTree) {
                printf(" > Scan Time\n");
            }
        }
        
        else {
            if (printTree) {
                printf(" > %#02lx %#02lx\n", page, usage);
            }
        }
    }
}









#pragma mark - Propagate Touch Data to next layer


void PrintTouchCollection(HIDDeviceState *device, IOHIDElementRef collection) {
    CFArrayRef children = IOHIDElementGetChildren(collection);
    
    // get stored values of all touches
    for (CFIndex i=0; i<CFArrayGetCount(children); i++) {
        IOHIDElementRef element = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        
        CFIndex page = IOHIDElementGetUsagePage(element);
        CFIndex usage = IOHIDElementGetUsage(element);
        CFIndex cookie = IOHIDElementGetCookie(element);
        CFIndex value = ValueOfElement(device, element);
        
        char pageDescr[6]  = "(---)";
        char usageDescr[10] = "(-------)";
        
        if (page == kHIDPage_GenericDesktop) {
            strcpy(pageDescr, "(GD) ");
            if (usage == kHIDUsage_GD_X) {
                strcpy(usageDescr, "(X)      ");
            } else if (usage == kHIDUsage_GD_Y) {
                strcpy(usageDescr, "(Y)      ");
            }
            
        } else if (page == kHIDPage_Digitizer) {
            strcpy(pageDescr, "(Dig)");
            
            if (usage == kHIDUsage_Dig_TipSwitch) {
                strcpy(usageDescr, "(Tip)    ");
            } else if (usage == kHIDUsage_Dig_ContactIdentifier) {
                strcpy(usageDescr, "(Cont ID)");
            } else if (usage == kHIDUsage_Dig_ContactCount) {
                strcpy(usageDescr, "(ContCnt)");
            } else if (usage == kHIDUsage_Dig_TouchValid) {
                strcpy(usageDescr, "(IsValid)");
            } else if (usage == kHIDUsage_Dig_RelativeScanTime) {
                strcpy(usageDescr, "(ScnTime)");
            } else if (usage == kHIDUsage_Dig_Width) {
                strcpy(usageDescr, "(Width)  ");
            } else if (usage == kHIDUsage_Dig_Height) {
                strcpy(usageDescr, "(Height) ");
            } else if (usage == kHIDUsage_Dig_Azimuth) {
                strcpy(usageDescr, "(Azimuth)");
            }
        }
        
        
        
        printf("[%ld]\t%#02lx\t%#02lx %s\t %8ld\n", (long)cookie, page, usage, usageDescr,  value);
    }
    printf("\n");
}


/**
 Dispatches touch data for the given collection, but only if all values needed were received
 */

void DispatchTouchDataForCollection(HIDDeviceState *device, IOHIDElementRef collection) {
    
    CFArrayRef children = IOHIDElementGetChildren(collection);
    
    CGFloat x = -1;
    CGFloat y = -1;
    
    CFIndex contactID = 0;
    CFIndex tipSwitch = 0;
    CFIndex isValid = 0;
    
    CFIndex width   = kCFNotFound;
    CFIndex height  = kCFNotFound;
    CFIndex azimuth = kCFNotFound;
    
    // get stored values of all touches
    for (CFIndex i=0; i<CFArrayGetCount(children); i++) {
        IOHIDElementRef element = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        
        CFIndex page = IOHIDElementGetUsagePage(element);
        CFIndex usage = IOHIDElementGetUsage(element);
        CFIndex value = ValueOfElement(device, element);
        
        if (value != kCFNotFound) {
            if (page == kHIDPage_GenericDesktop) {
                if (usage == kHIDUsage_GD_X) {
                    CGFloat min = (CGFloat)IOHIDElementGetLogicalMin(element);
                    CGFloat max = (CGFloat)IOHIDElementGetLogicalMax(element);
                    CGFloat curr = (CGFloat)value;
                    x = ( (curr - min) / (max - min) ) + min;
                }
                
                else if (usage == kHIDUsage_GD_Y) {
                    CGFloat min = (CGFloat)IOHIDElementGetLogicalMin(element);
                    CGFloat max = (CGFloat)IOHIDElementGetLogicalMax(element);
                    CGFloat curr = (CGFloat)value;
                    y = ( (curr - min) / (max - min) ) + min;
                }
            } //kHIDPage_GenericDesktop
            
            else if (page == kHIDPage_Digitizer) {
                if (usage == kHIDUsage_Dig_ContactIdentifier) {
                    contactID = value;
                } else if (usage == kHIDUsage_Dig_TipSwitch) {
                    tipSwitch = value;
                } else if (usage == kHIDUsage_Dig_TouchValid) {
                    isValid = value;
                } else if (usage == kHIDUsage_Dig_Width) {
                    width = value;
                } else if (usage == kHIDUsage_Dig_Height) {
                    height = value;
                } else if (usage == kHIDUsage_Dig_Azimuth) {
                    azimuth = value;
                }
            } // kHIDPage_Digitizer
        }
    }
    TouchInputManagerUpdateTouchPosition(gTouchManager, device->locationID, contactID, x, y, (int)tipSwitch, (int)isValid);
    
    //    if (width != kCFNotFound && height != kCFNotFound && azimuth != kCFNotFound) {
    //        TouchInputManagerUpdateTouchSize(gTouchManager, contactID, (CGFloat)width, (CGFloat)height, (CGFloat)azimuth);
    //    }
    
}



void DispatchTouches(HIDDeviceState *device) {
    
    CFIndex numCollections = CFArrayGetCount(device->touchCollectionElements);
    CFIndex remainingUpdates = device->contactCount - device->hybridOffset;
    
    CFIndex numUpdates = numCollections;
    if (remainingUpdates < numCollections) {
        numUpdates = remainingUpdates;
    }
    
    CFIndex numElementsToPost = CFArrayGetCount(device->touchCollectionElements);
    if (numUpdates < numElementsToPost)
        numElementsToPost = numUpdates;
    
    // update the touch data
    for (CFIndex i=0; i<numElementsToPost; i++) {
        IOHIDElementRef collection = (IOHIDElementRef)CFArrayGetValueAtIndex(device->touchCollectionElements, i);
        DispatchTouchDataForCollection(device, collection);
    }
    
    device->hybridOffset = device->hybridOffset + numUpdates;
    
    if (device->hybridOffset == device->contactCount) {
        device->hybridOffset = 0;
    }
    
    if (device->hybridOffset == 0) {
        TouchInputManagerDidProcessReport(gTouchManager, device->locationID);
    }
    
}



#pragma mark - Exclusive HID Usage (Seizing)

/*!
 Opt-in exclusive access. When enabled, every accepted touch interface (current andfuture) is seized so macOS no longer receives its events.
 If currently running, it cycles the HIDManager to apply changes.
 */
void SetTouchDevicesSeized(bool seize) {
    if (gSeizeTouchDevices == seize) {
        return;
    }
    gSeizeTouchDevices = seize;

    if (gHidManager) {
        CloseHIDManager();
        OpenHIDManager(gTouchManager);
    }
}



#pragma mark - Callbacks

/*!
 @param context void * pointer to your data, often a pointer to an object.
 @param result Completion result of desired operation.
 @param inSender Interface instance sending the completion routine.
 */

static void Handle_QueueValueAvailable(
    void * _Nullable        context,
    IOReturn                result,
    void * _Nullable        inSender
) {
    HIDDeviceState *device = DeviceStateForRef((IOHIDDeviceRef)context);
    if (!device) return;

    do {
        IOHIDValueRef valueRef = IOHIDQueueCopyNextValueWithTimeout((IOHIDQueueRef) inSender, 0.);
        if (!valueRef)  {
            // finished processing 1 report
            DispatchTouches(device);
            break;
        }
        // process the HID value reference
        StoreInputValue(device, valueRef);
        
        // Don't forget to release our HID value reference
        CFRelease(valueRef);
    } while (1) ;
}


/// The top-level (application) collection an element belongs to.
static IOHIDElementRef ApplicationCollectionOf(IOHIDElementRef elem) {
    IOHIDElementRef current = elem;
    IOHIDElementRef parent;
    while ((parent = IOHIDElementGetParent(current)) != NULL) {
        current = parent;
    }
    return current;
}

static Boolean IsApplicationCollection(IOHIDElementRef el, uint32_t page, uint32_t usage) {
    return IOHIDElementGetType(el) == kIOHIDElementTypeCollection
        && IOHIDElementGetCollectionType(el) == kIOHIDElementCollectionTypeApplication
        && IOHIDElementGetUsagePage(el) == page
        && IOHIDElementGetUsage(el) == usage;
}

/// Number of logical sub-collections carrying a ContactIdentifier, i.e. finger slots.
static CFIndex CountContactSlots(IOHIDElementRef collection) {
    CFIndex slots = 0;
    CFArrayRef kids = IOHIDElementGetChildren(collection);
    for (CFIndex i = 0; kids && i < CFArrayGetCount(kids); i++) {
        IOHIDElementRef kid = (IOHIDElementRef)CFArrayGetValueAtIndex(kids, i);
        if (IOHIDElementGetType(kid) != kIOHIDElementTypeCollection) continue;
        CFArrayRef grandkids = IOHIDElementGetChildren(kid);
        for (CFIndex j = 0; grandkids && j < CFArrayGetCount(grandkids); j++) {
            IOHIDElementRef g = (IOHIDElementRef)CFArrayGetValueAtIndex(grandkids, j);
            if (IOHIDElementGetUsagePage(g) == kHIDPage_Digitizer &&
                IOHIDElementGetUsage(g) == kHIDUsage_Dig_ContactIdentifier) {
                slots++;
                break;
            }
        }
    }
    return slots;
}

/// Finds the Digitizer/Touch Screen application collection with the most finger slots.
/// Returns a retained element, or NULL.
static IOHIDElementRef CopyTouchscreenCollection(IOHIDDeviceRef dev) {
    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
    if (!elements) return NULL;

    IOHIDElementRef best = NULL;
    CFIndex bestSlots = -1;
    for (CFIndex i = 0; i < CFArrayGetCount(elements); i++) {
        IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (!IsApplicationCollection(el, kHIDPage_Digitizer, kHIDUsage_Dig_TouchScreen)) continue;
        CFIndex slots = CountContactSlots(el);
        if (slots > bestSlots) {
            best = el;
            bestSlots = slots;
        }
    }
    if (best) CFRetain(best);
    CFRelease(elements);
    return best;
}

/**
 Many digitizers boot as a single-touch mouse and only report multitouch once the host sets
 Device Mode (in the Device Configuration collection) to "multi-input", which Windows does on
 every connect. The setting is lost on unplug or power loss. Devices without the collection
 are left alone.
 */
static void RequestMultiInputMode(IOHIDDeviceRef dev) {
    const CFIndex kDeviceModeMultiInput = 2;

    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
    if (!elements) return;

    for (CFIndex i = 0; i < CFArrayGetCount(elements); i++) {
        IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (IOHIDElementGetType(el) != kIOHIDElementTypeFeature ||
            IOHIDElementGetUsagePage(el) != kHIDPage_Digitizer ||
            IOHIDElementGetUsage(el) != 0x52 /* Device Mode */ ||
            !IsApplicationCollection(ApplicationCollectionOf(el), kHIDPage_Digitizer, 0x0E /* Device Configuration */)) {
            continue;
        }
        IOHIDValueRef value = IOHIDValueCreateWithIntegerValue(kCFAllocatorDefault, el, 0, kDeviceModeMultiInput);
        IOReturn result = IOHIDDeviceSetValue(dev, el, value);
        CFRelease(value);
        printf("Requested multi-input Device Mode: 0x%08x\n", result);
    }
    CFRelease(elements);
}


static void Handle_InputValueCallback (
    void *          inContext,      // context from IOHIDManagerRegisterInputValueCallback
    IOReturn        inResult,       // completion result for the input value operation
    void *          inSender,       // the IOHIDManagerRef
    IOHIDValueRef   inIOHIDValueRef // the new element value
) {
    HIDDeviceState *device = DeviceStateForRef((IOHIDDeviceRef)inContext);
    if (!device) return;

    IOHIDElementRef elem = IOHIDValueGetElement(inIOHIDValueRef);

    // Combo devices put a mouse fallback (and vendor collections) on the same interface.
    // Their reports must neither be read as touches nor pick the collection we parse.
    if (device->touchscreenCollection &&
        !CFEqual(ApplicationCollectionOf(elem), device->touchscreenCollection)) {
        return;
    }

    if(!device->areElementRefsSet) {
        // Only reached when no touchscreen collection was found up front.
        IdentifyElements(device, elem, TRUE);
        device->areElementRefsSet = TRUE;
    }

    //PrintInput(inIOHIDValueRef);

    Boolean added = IOHIDQueueContainsElement(device->queue, elem);
    if(!added) {
        IOHIDQueueAddElement(device->queue, elem);
        StoreInputValue(device, inIOHIDValueRef);
    }
    
}








/**
 Counts the logical collections that contain a ContactIdentifier, i.e. the number of
 simultaneous touch contacts this HID interface can report. This is how we tell the real
 multitouch surface (several contacts) apart from a sibling interface that only exposes a
 single-pointer or pen path (one or zero contacts) under the same locationID.
 */
static CFIndex CountContactCollections(IOHIDDeviceRef dev) {
    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
    if (!elements) return 0;

    CFIndex contactCollections = 0;
    CFIndex count = CFArrayGetCount(elements);
    for (CFIndex i = 0; i < count; i++) {
        IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (IOHIDElementGetType(el) != kIOHIDElementTypeCollection) continue;
        if (IOHIDElementGetCollectionType(el) != kIOHIDElementCollectionTypeLogical) continue;

        CFArrayRef kids = IOHIDElementGetChildren(el);
        for (CFIndex j = 0; j < CFArrayGetCount(kids); j++) {
            IOHIDElementRef kid = (IOHIDElementRef)CFArrayGetValueAtIndex(kids, j);
            if (IOHIDElementGetUsagePage(kid) == kHIDPage_Digitizer &&
                IOHIDElementGetUsage(kid) == kHIDUsage_Dig_ContactIdentifier) {
                contactCollections++;
                break;
            }
        }
    }
    CFRelease(elements);
    return contactCollections;
}



#pragma mark - Companion Pointer Suppression

// A combo touchscreen exposes a Generic Desktop mouse/pointer interface next to the real
// touchscreen interface, under the same USB locationID. macOS opens that fallback as an
// absolute mouse on the primary display, so every touch also clicks the built-in screen.
// Seizing a single IOHIDDevice directly is not enough on DriverKit HID devices: the system
// event service can keep receiving reports. A dedicated IOHIDManager opened with
// kIOHIDOptionsTypeSeizeDevice does take exclusive ownership, so use one matched narrowly
// to this touchscreen's own vendor/product/locationID and Generic Desktop Mouse/Pointer.
// The built-in trackpad, real mice, and the touchscreen's Digitizer interface are untouched.

static IOHIDManagerRef gCompanionManager = NULL;
static int gCompanionManagerGeneration = 0;

// WCH 27C0:0859 ("wch.cn TouchScreen", used by many portable touchscreens) exposes its
// touches only on the Generic Desktop Mouse interface as a 7-byte absolute report:
//   [0]=report ID 7, [1]=tip switch, [2..3]=X (0…16383), [4..5]=Y (0…9599), [6]=wheel
// Its Digitizer/Touch Screen interface is enumerated but never reports touches. When that
// mouse interface is matched below we therefore feed its reports into the touch manager as
// single-finger touches instead of discarding them.
#define kWCHVendorID 0x27C0
#define kWCHProductID 0x0859
#define kWCHTouchReportID 7
#define kWCHTouchReportLength 7
#define kWCHRawXMax 16383.0
#define kWCHRawYMax 9599.0

typedef struct {
    Boolean active;
    uint32_t locationID;
    Boolean isWCHTouch;
    IOHIDDeviceRef device;
    uint8_t reportBuffer[256];
} CompanionDevice;

static CompanionDevice gCompanionDevices[kMaxTouchscreens * 2];

static void HandleWCHInputReport(void *context, IOReturn result, void *sender,
                                 IOHIDReportType type, uint32_t reportID,
                                 uint8_t *report, CFIndex reportLength) {
    CompanionDevice *companion = (CompanionDevice *)context;
    if (!companion || !companion->active || !companion->isWCHTouch) return;
    if (result != kIOReturnSuccess || type != kIOHIDReportTypeInput) return;
    if (reportID != kWCHTouchReportID || reportLength < kWCHTouchReportLength) return;

    Boolean isDown = report[1] != 0;
    int rawX = (int)report[2] | ((int)report[3] << 8);
    int rawY = (int)report[4] | ((int)report[5] << 8);

    CGFloat x = rawX / kWCHRawXMax;
    CGFloat y = rawY / kWCHRawYMax;
    if (x < 0) x = 0; else if (x > 1) x = 1;
    if (y < 0) y = 0; else if (y > 1) y = 1;

    TouchInputManagerUpdateTouchPosition(gTouchManager, companion->locationID, 0, x, y,
                                         isDown ? 1 : 0, 1);
    TouchInputManagerDidProcessReport(gTouchManager, companion->locationID);
}

static CompanionDevice *CompanionForDevice(IOHIDDeviceRef device) {
    for (int i = 0; i < kMaxTouchscreens * 2; i++) {
        if (gCompanionDevices[i].active && gCompanionDevices[i].device == device) {
            return &gCompanionDevices[i];
        }
    }
    return NULL;
}

static void HandleCompanionDeviceMatched(void *context, IOReturn result, void *sender,
                                         IOHIDDeviceRef device) {
    if (!device || CompanionForDevice(device)) return;

    CompanionDevice *slot = NULL;
    for (int i = 0; i < kMaxTouchscreens * 2; i++) {
        if (!gCompanionDevices[i].active) {
            slot = &gCompanionDevices[i];
            break;
        }
    }
    if (!slot) return;
    memset(slot, 0, sizeof(*slot));

    CFNumberRef locRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDLocationIDKey));
    CFNumberRef pageRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDPrimaryUsagePageKey));
    CFNumberRef usageRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDPrimaryUsageKey));
    CFNumberRef vidRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDVendorIDKey));
    CFNumberRef pidRef = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDProductIDKey));
    uint32_t loc = 0;
    long page = 0, usage = 0;
    int vid = 0, pid = 0;
    if (locRef) CFNumberGetValue(locRef, kCFNumberSInt32Type, &loc);
    if (pageRef) CFNumberGetValue(pageRef, kCFNumberLongType, &page);
    if (usageRef) CFNumberGetValue(usageRef, kCFNumberLongType, &usage);
    if (vidRef) CFNumberGetValue(vidRef, kCFNumberIntType, &vid);
    if (pidRef) CFNumberGetValue(pidRef, kCFNumberIntType, &pid);

    slot->active = TRUE;
    slot->locationID = loc;
    slot->device = device;
    slot->isWCHTouch = (vid == kWCHVendorID && pid == kWCHProductID &&
                        page == kHIDPage_GenericDesktop && usage == kHIDUsage_GD_Mouse);
    if (!slot->isWCHTouch) return;   // still seized by the manager, just not parsed

    IOHIDDeviceRegisterInputReportCallback(device, slot->reportBuffer,
                                           sizeof(slot->reportBuffer),
                                           HandleWCHInputReport, slot);
}

static void HandleCompanionDeviceRemoved(void *context, IOReturn result, void *sender,
                                         IOHIDDeviceRef device) {
    CompanionDevice *companion = CompanionForDevice(device);
    if (companion) memset(companion, 0, sizeof(*companion));
}

static void RegisterMatchedCompanionDevices(void) {
    if (!gCompanionManager) return;
    CFSetRef devices = IOHIDManagerCopyDevices(gCompanionManager);
    if (!devices) return;
    CFIndex count = CFSetGetCount(devices);
    if (count > 0) {
        const void **values = calloc((size_t)count, sizeof(void *));
        if (values) {
            CFSetGetValues(devices, values);
            for (CFIndex i = 0; i < count; i++) {
                HandleCompanionDeviceMatched(NULL, kIOReturnSuccess, NULL,
                                             (IOHIDDeviceRef)values[i]);
            }
            free(values);
        }
    }
    CFRelease(devices);
}

static void CloseCompanionManager(void) {
    gCompanionManagerGeneration++;   // invalidates any pending open retry
    memset(gCompanionDevices, 0, sizeof(gCompanionDevices));
    if (!gCompanionManager) return;

    IOHIDManagerClose(gCompanionManager, kIOHIDOptionsTypeNone);
    if (gRunLoopRef) {
        IOHIDManagerUnscheduleFromRunLoop(gCompanionManager, gRunLoopRef, kCFRunLoopCommonModes);
    }
    CFRelease(gCompanionManager);
    gCompanionManager = NULL;
}

static CFMutableDictionaryRef CreateCompanionMatchingDictionary(uint32_t locationID,
                                                                 int vendorID, int productID,
                                                                 UInt32 usage) {
    CFMutableDictionaryRef match = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    UInt32 page = kHIDPage_GenericDesktop;
    int loc = (int)locationID;
    CFNumberRef pageRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &page);
    CFNumberRef usageRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &usage);
    CFNumberRef vendorRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vendorID);
    CFNumberRef productRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &productID);
    CFNumberRef locationRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &loc);
    CFDictionarySetValue(match, CFSTR(kIOHIDDeviceUsagePageKey), pageRef);
    CFDictionarySetValue(match, CFSTR(kIOHIDDeviceUsageKey), usageRef);
    CFDictionarySetValue(match, CFSTR(kIOHIDVendorIDKey), vendorRef);
    CFDictionarySetValue(match, CFSTR(kIOHIDProductIDKey), productRef);
    CFDictionarySetValue(match, CFSTR(kIOHIDLocationIDKey), locationRef);
    CFRelease(pageRef);
    CFRelease(usageRef);
    CFRelease(vendorRef);
    CFRelease(productRef);
    CFRelease(locationRef);
    return match;
}

static void OpenCompanionManagerWithRetry(int generation, int attempt) {
    if (!gCompanionManager || generation != gCompanionManagerGeneration) return;

    IOReturn result = IOHIDManagerOpen(gCompanionManager, kIOHIDOptionsTypeSeizeDevice);
    if (result == kIOReturnSuccess) {
        RegisterMatchedCompanionDevices();
        return;
    }

    // A sibling interface may not be ready for exclusive access immediately after enumeration.
    if (attempt < 3) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            OpenCompanionManagerWithRetry(generation, attempt + 1);
        });
    } else {
        fprintf(stderr, "Could not seize touchscreen pointer fallback interfaces: 0x%08x\n", result);
    }
}

/// Rebuilds the companion manager for the currently registered touchscreens. Call after a
/// touchscreen is accepted, removed, or swapped, and when the main manager is closed.
static void RebuildCompanionManager(void) {
    CloseCompanionManager();

    if (gDeviceCount == 0) return;

    CFMutableArrayRef matches = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    for (int i = 0; i < gDeviceCount; i++) {
        if (!gDevices[i].isActive || !gDevices[i].device) continue;

        CFNumberRef vendorRef = IOHIDDeviceGetProperty(gDevices[i].device, CFSTR(kIOHIDVendorIDKey));
        CFNumberRef productRef = IOHIDDeviceGetProperty(gDevices[i].device, CFSTR(kIOHIDProductIDKey));
        int vendorID = 0, productID = 0;
        if (vendorRef) CFNumberGetValue(vendorRef, kCFNumberIntType, &vendorID);
        if (productRef) CFNumberGetValue(productRef, kCFNumberIntType, &productID);
        if (vendorID == 0 || productID == 0) continue;

        CFDictionaryRef mouse = CreateCompanionMatchingDictionary(
            gDevices[i].locationID, vendorID, productID, kHIDUsage_GD_Mouse);
        CFDictionaryRef pointer = CreateCompanionMatchingDictionary(
            gDevices[i].locationID, vendorID, productID, kHIDUsage_GD_Pointer);
        CFArrayAppendValue(matches, mouse);
        CFArrayAppendValue(matches, pointer);
        CFRelease(mouse);
        CFRelease(pointer);
    }

    if (CFArrayGetCount(matches) == 0) {
        CFRelease(matches);
        return;
    }

    gCompanionManager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    IOHIDManagerSetDeviceMatchingMultiple(gCompanionManager, matches);
    CFRelease(matches);
    IOHIDManagerRegisterDeviceMatchingCallback(gCompanionManager, HandleCompanionDeviceMatched, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(gCompanionManager, HandleCompanionDeviceRemoved, NULL);
    IOHIDManagerScheduleWithRunLoop(gCompanionManager, CFRunLoopGetMain(), kCFRunLoopCommonModes);

    OpenCompanionManagerWithRetry(gCompanionManagerGeneration, 0);
}

// Allocates device state and wires up the queue + input callbacks for an interface we've
// decided to treat as the active touchscreen. The callback context is the device ref so
// callbacks resolve to the right per-interface state even when locationIDs collide.
static HIDDeviceState* RegisterTouchDevice(IOHIDDeviceRef dev, uint32_t locationID, CFIndex contactCount) {
    HIDDeviceState *device = AllocateDeviceState(dev, locationID);
    if (!device) return NULL;
    device->contactCollectionCount = contactCount;

    device->touchscreenCollection = CopyTouchscreenCollection(dev);
    if (device->touchscreenCollection) {
        IdentifyElements(device, device->touchscreenCollection, TRUE);
        device->areElementRefsSet = TRUE;
    }

    RequestMultiInputMode(dev);

    void *context = (void *)dev;

    IOHIDQueueRef queue = IOHIDQueueCreate(kCFAllocatorDefault, dev, 1000, kNilOptions);
    IOHIDQueueRegisterValueAvailableCallback(queue, Handle_QueueValueAvailable, context);
    IOHIDQueueStart(queue);
    device->queue = queue;
    IOHIDQueueScheduleWithRunLoop(queue, gRunLoopRef, kCFRunLoopCommonModes);

    IOHIDDeviceRegisterInputValueCallback(dev, Handle_InputValueCallback, context);

    return device;
}


// this will be called when the HID Manager matches a new (hot plugged) HID device
static void Handle_DeviceMatchingCallback(
    void *          inContext,       // context from IOHIDManagerRegisterDeviceMatchingCallback
    IOReturn        inResult,        // the result of the matching operation
    void *          inSender,        // the IOHIDManagerRef for the new device
    IOHIDDeviceRef  inIOHIDDeviceRef // the new HID device
) {
    printf("%s(context: %p, result: %d, sender: %p, device: %p).\n",
           __PRETTY_FUNCTION__, inContext, inResult, inSender, (void*) inIOHIDDeviceRef);

    // read the location ID for this device
    CFNumberRef locationRef = IOHIDDeviceGetProperty(inIOHIDDeviceRef, CFSTR(kIOHIDLocationIDKey));
    uint32_t locationID = 0;
    if (locationRef) {
        CFNumberGetValue(locationRef, kCFNumberSInt32Type, &locationID);
    }

    printf("Touchscreen connected with locationID: 0x%08x\n", locationID);

    // A combo digitizer exposes several interfaces under one locationID. Keep only the one
    // that actually carries multitouch: the interface with the most contact collections.
    CFIndex contactCount = CountContactCollections(inIOHIDDeviceRef);
    HIDDeviceState *existing = RegisteredDeviceForLocationID(locationID);

    if (existing == NULL) {
        if (RegisterTouchDevice(inIOHIDDeviceRef, locationID, contactCount)) {
            RebuildCompanionManager();
            TouchInputManagerDidConnectTouchscreen(gTouchManager, locationID);
        }
    } else if (contactCount > existing->contactCollectionCount) {
        // A better interface for an already-connected screen arrived (connect order is not
        // deterministic). Swap to it without bothering the upper layer — the locationID,
        // which is all the upper layer keys on, stays connected throughout.
        printf("Switching primary interface for 0x%08x: %ld -> %ld contact collections\n",
               locationID, existing->contactCollectionCount, contactCount);
        IOHIDDeviceRef oldDev = existing->device;
        IOHIDDeviceRegisterInputValueCallback(oldDev, NULL, NULL);
        DeallocateDeviceState(oldDev);
        if (RegisterTouchDevice(inIOHIDDeviceRef, locationID, contactCount)) {
            RebuildCompanionManager();
        }
    } else {
        printf("Ignoring secondary interface for 0x%08x (%ld <= %ld contact collections)\n",
               locationID, contactCount, existing->contactCollectionCount);
    }
}   // Handle_DeviceMatchingCallback



// this will be called when a HID device is removed (unplugged)
static void Handle_RemovalCallback(
                                   void *         inContext,       // context from IOHIDManagerRegisterDeviceMatchingCallback
                                   IOReturn       inResult,        // the result of the removing operation
                                   void *         inSender,        // the IOHIDManagerRef for the device being removed
                                   IOHIDDeviceRef inIOHIDDeviceRef // the removed HID device
) {
    printf("%s(context: %p, result: %d, sender: %p, device: %p).\n",
           __PRETTY_FUNCTION__, inContext, inResult, inSender, (void*) inIOHIDDeviceRef);
    
    // Only the interface we actually registered as the touchscreen has state. Secondary
    // interfaces we ignored at match time have none, so their removal is a no-op and must
    // not tell the upper layer the screen went away while the primary is still present.
    HIDDeviceState *device = DeviceStateForRef(inIOHIDDeviceRef);
    if (!device) return;

    uint32_t locationID = device->locationID;
    printf("Touchscreen disconnected with locationID: 0x%08x\n", locationID);

    DeallocateDeviceState(inIOHIDDeviceRef);
    RebuildCompanionManager();

    TouchInputManagerDidDisconnectTouchscreen(gTouchManager, locationID);
}   // Handle_RemovalCallback



#pragma mark - Start / Stop


// function to create matching dictionary
static CFMutableDictionaryRef CreateDeviceMatchingDictionary(UInt32 inUsagePage, UInt32 inUsage) {
    // create a dictionary to add usage page/usages to
    CFMutableDictionaryRef result = CFDictionaryCreateMutable(
                                                              kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (result) {
        if (inUsagePage) {
            // Add key for device type to refine the matching dictionary.
            CFNumberRef pageCFNumberRef = CFNumberCreate(
                                                         kCFAllocatorDefault, kCFNumberIntType, &inUsagePage);
            if (pageCFNumberRef) {
                CFDictionarySetValue(result,
                                     CFSTR(kIOHIDDeviceUsagePageKey), pageCFNumberRef);
                CFRelease(pageCFNumberRef);
                
                // note: the usage is only valid if the usage page is also defined
                if (inUsage) {
                    CFNumberRef usageCFNumberRef = CFNumberCreate(
                                                                  kCFAllocatorDefault, kCFNumberIntType, &inUsage);
                    if (usageCFNumberRef) {
                        CFDictionarySetValue(result,
                                             CFSTR(kIOHIDDeviceUsageKey), usageCFNumberRef);
                        CFRelease(usageCFNumberRef);
                    } else {
                        fprintf(stderr, "%s: CFNumberCreate(usage) failed.", __PRETTY_FUNCTION__);
                    }
                }
            } else {
                fprintf(stderr, "%s: CFNumberCreate(usage page) failed.", __PRETTY_FUNCTION__);
            }
        }
    } else {
        fprintf(stderr, "%s: CFDictionaryCreateMutable failed.", __PRETTY_FUNCTION__);
    }
    return result;
}   // CreateDeviceMatchingDictionary





void OpenHIDManager(void *delegate) {
    gTouchManager = delegate;
    
    
    gHidManager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    
    if (CFGetTypeID(gHidManager) != IOHIDManagerGetTypeID()) {
        printf("OH CRAP THIS IS NOT AN HID MANAGER");
    }
    
    
    //    CFMutableDictionaryRef keyboard =
    //    CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_Pen);
    //    CFMutableDictionaryRef keypad =
    //    CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_Touch);
    
    CFMutableDictionaryRef matchesList[] = {
        CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_TouchScreen),
    };
    
    
    
    CFArrayRef matches = CFArrayCreate(kCFAllocatorDefault,
                                       (const void **)matchesList, 1, NULL);
    IOHIDManagerSetDeviceMatchingMultiple(gHidManager, matches);
    CFRelease(matches);
    
    IOHIDManagerRegisterDeviceMatchingCallback(gHidManager, Handle_DeviceMatchingCallback, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(gHidManager, Handle_RemovalCallback, NULL);
    
    //    IOHIDManagerRegisterInputReportWithTimeStampCallback(gHidManager, Handle_ReportCallback, NULL);
    
    
    gRunLoopRef = CFRunLoopGetMain();
    
    IOHIDManagerScheduleWithRunLoop(gHidManager, gRunLoopRef,
                                    kCFRunLoopCommonModes);
    
    IOHIDOptionsType openOptions = gSeizeTouchDevices ? kIOHIDOptionsTypeSeizeDevice : kIOHIDOptionsTypeNone;
    IOReturn openResult = IOHIDManagerOpen(gHidManager, openOptions);
    if (openResult != kIOReturnSuccess) {
        fprintf(stderr, "IOHIDManagerOpen failed: 0x%08x\n", openResult);
    }
}



void CloseHIDManager(void) {
    // clean up all active device states
    while (gDeviceCount > 0) {
        uint32_t locationID = gDevices[0].locationID;
        DeallocateDeviceState(gDevices[0].device);
        TouchInputManagerDidDisconnectTouchscreen(gTouchManager, locationID);
    }
    CloseCompanionManager();

    IOHIDManagerUnscheduleFromRunLoop(gHidManager, gRunLoopRef, kCFRunLoopCommonModes);
    IOHIDManagerClose(gHidManager, kIOHIDOptionsTypeNone);
    CFRelease(gHidManager);
    gHidManager = NULL;
}

