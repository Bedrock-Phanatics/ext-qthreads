--TEST--
Test ThreadSafeArray::chunk() with zero and negative sizes
--FILE--
<?php

use pmmp\thread\ThreadSafeArray;

$tsa = ThreadSafeArray::fromArray([1, 2, 3]);
var_dump($tsa->chunk(0));
var_dump($tsa->chunk(-5));
var_dump(count($tsa));
var_dump($tsa->chunk(2));
var_dump(count($tsa));
?>
--EXPECT--
array(0) {
}
array(0) {
}
int(3)
array(2) {
  [0]=>
  int(1)
  [1]=>
  int(2)
}
int(1)
