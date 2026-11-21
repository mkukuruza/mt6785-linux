// SPDX-License-Identifier: GPL-2.0

#include <linux/gpio/consumer.h>

__rust_helper struct gpio_desc *
rust_helper_devm_gpiod_get_optional(struct device *dev, const char *con_id,
				    enum gpiod_flags flags)
{
	return devm_gpiod_get_optional(dev, con_id, flags);
}

__rust_helper void rust_helper_gpiod_set_value_cansleep(struct gpio_desc *desc,
						      int value)
{
	gpiod_set_value_cansleep(desc, value);
}
