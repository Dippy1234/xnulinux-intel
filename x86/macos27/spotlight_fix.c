// SPDX-License-Identifier: GPL-2.0-only
/*
 * macOS 27.2.1's x86_64 SpotlightDaemon sends -compiledRankingFactsConfiguration to each query's CSSearchQueryContext, but
 * the x86_64 CoreSpotlight has no such method: corespotlightd and managedcorespotlightd ended at every search. Loaded by
 * those two, this gives the class the method: NULL, no ranking configuration (a later macOS's own method is left alone).
 */
#include <objc/runtime.h>
#include <stddef.h>

static const void *no_configuration(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return NULL;
}

__attribute__((constructor)) static void spotlight_fix(void)
{
	Class c = objc_getClass("CSSearchQueryContext");

	if (c)
		class_addMethod(c, sel_registerName("compiledRankingFactsConfiguration"), (IMP)no_configuration, "^v@:");
}
