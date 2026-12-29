--TEST--
Test that failed nested array coercion during ThreadSafeArray::merge() does not partially mutate the target
--FILE--
<?php

use pmmp\thread\NonThreadSafeValueError;
use pmmp\thread\ThreadSafeArray;

$tsa = new ThreadSafeArray();
$tsa["keep"] = 123;

try{
	$tsa->merge(["bad" => [1, new \stdClass()]]);
	echo "UNEXPECTED\n";
}catch(NonThreadSafeValueError $e){
	echo "CAUGHT\n";
}

var_dump(isset($tsa["bad"]));
var_dump($tsa["keep"]);
var_dump(count($tsa));
?>
--EXPECT--
CAUGHT
bool(false)
int(123)
int(1)
