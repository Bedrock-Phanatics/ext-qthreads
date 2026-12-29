--TEST--
Test that overwriting cached string, ThreadSafe, or Closure values with scalars or permanent strings does not return stale cached values
--FILE--
<?php

use pmmp\thread\ThreadSafe;
use pmmp\thread\ThreadSafeArray;

class Box extends ThreadSafe{
	public mixed $v = null;
}

$tsa = new ThreadSafeArray();
$box = new Box();

$dyn = substr("dynamic_payload_x", 0, 15);
$inner = new ThreadSafeArray();
$inner["a"] = 1;
$fn = static fn() : int => 7;

$cachedValues = [$dyn, $inner, $fn];
$scalars = ["", 0, 42, false, true, 3.5, null];

foreach($cachedValues as $cached){
	foreach($scalars as $scalar){
		$tsa["k"] = $cached;
		$_ = $tsa["k"]; //ensure local cache is populated and modcount is in sync
		$tsa["k"] = $scalar;
		if($tsa["k"] !== $scalar){
			echo "TSA stale for " . get_debug_type($cached) . " -> " . var_export($scalar, true) . "\n";
		}

		$box->v = $cached;
		$_ = $box->v;
		$box->v = $scalar;
		if($box->v !== $scalar){
			echo "OBJ stale for " . get_debug_type($cached) . " -> " . var_export($scalar, true) . "\n";
		}
	}
}
echo "OK\n";
?>
--EXPECT--
OK
