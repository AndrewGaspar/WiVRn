// clang-format off
#pragma once

#include <openxr/openxr.h>

// Minimal vendored declarations for the XR_META_boundary_visibility extension
// (OpenXR registry extension 529). WiVRn currently pins OpenXR-SDK 1.1.58, whose
// headers predate this extension, so the symbols are declared here exactly as in
// the Khronos registry (specification/registry/xr.xml, KhronosGroup/OpenXR-SDK).
// The whole block is guarded so it becomes a no-op once the pinned SDK ships it.
#ifndef XR_META_boundary_visibility

// XR_META_boundary_visibility is a preprocessor guard. Do not pass it to API calls.
#define XR_META_boundary_visibility 1
#define XR_META_boundary_visibility_SPEC_VERSION 1
#define XR_META_BOUNDARY_VISIBILITY_EXTENSION_NAME "XR_META_boundary_visibility"

// New XrStructureType / XrResult enumerators. These extend runtime OpenXR enums
// that we cannot append to from here, so they are provided as typed constants.
#define XR_TYPE_SYSTEM_BOUNDARY_VISIBILITY_PROPERTIES_META ((XrStructureType)1000528000)
#define XR_TYPE_EVENT_DATA_BOUNDARY_VISIBILITY_CHANGED_META ((XrStructureType)1000528001)
// Success-category result (not an error): returned when suppression is declined,
// canonically because no passthrough layer is being rendered yet.
#define XR_BOUNDARY_VISIBILITY_SUPPRESSION_NOT_ALLOWED_META ((XrResult)1000528000)

typedef enum XrBoundaryVisibilityMETA {
	XR_BOUNDARY_VISIBILITY_NOT_SUPPRESSED_META = 1,
	XR_BOUNDARY_VISIBILITY_SUPPRESSED_META = 2,
	XR_BOUNDARY_VISIBILITY_MAX_ENUM_META = 0x7FFFFFFF
} XrBoundaryVisibilityMETA;

// XrSystemBoundaryVisibilityPropertiesMETA extends XrSystemProperties
typedef struct XrSystemBoundaryVisibilityPropertiesMETA {
	XrStructureType       type;
	void* XR_MAY_ALIAS    next;
	XrBool32              supportsBoundaryVisibility;
} XrSystemBoundaryVisibilityPropertiesMETA;

typedef struct XrEventDataBoundaryVisibilityChangedMETA {
	XrStructureType             type;
	const void* XR_MAY_ALIAS    next;
	XrBoundaryVisibilityMETA    boundaryVisibility;
} XrEventDataBoundaryVisibilityChangedMETA;

typedef XrResult (XRAPI_PTR *PFN_xrRequestBoundaryVisibilityMETA)(XrSession session, XrBoundaryVisibilityMETA boundaryVisibility);

#ifndef XR_NO_PROTOTYPES
#ifdef XR_EXTENSION_PROTOTYPES
XRAPI_ATTR XrResult XRAPI_CALL xrRequestBoundaryVisibilityMETA(
    XrSession                                   session,
    XrBoundaryVisibilityMETA                    boundaryVisibility);
#endif /* XR_EXTENSION_PROTOTYPES */
#endif /* !XR_NO_PROTOTYPES */

#endif /* XR_META_boundary_visibility */

// clang-format on
