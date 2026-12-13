/* Calculator result formatting: %.15g, no trailing zeros. */

#include "launcher/calculator.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

bool launcher_calculator_format_value(double value, char *buffer,
				      size_t buffer_size)
{
	int written;

	if (buffer == NULL || buffer_size == 0) {
		return false;
	}
	buffer[0] = '\0';
	if (!isfinite(value)) {
		return false;
	}
	if (value == 0.0) {
		value = 0.0; /* normalise -0 */
	}
	written = snprintf(buffer, buffer_size, "%.15g", value);
	return written >= 0 && (size_t)written < buffer_size;
}
