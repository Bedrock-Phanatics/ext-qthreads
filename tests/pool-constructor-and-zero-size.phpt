--TEST--
Test Pool constructor validation, zero-size submit rejection, and throwing worker constructor handling
--FILE--
<?php

use pmmp\thread\Pool;
use pmmp\thread\Runnable;
use pmmp\thread\Worker;

class NoopTask extends Runnable{
	public function run() : void{}
}

class ThrowingCtorWorker extends Worker{
	public bool $startCalled = false;

	public function __construct(){
		throw new \RuntimeException("ctor failed");
	}

	public function start(int $options = self::INHERIT_ALL) : bool{
		$this->startCalled = true;
		return parent::start($options);
	}
}

try{
	new Pool(-1);
	echo "UNEXPECTED negative\n";
}catch(\ValueError $e){
	echo "NEG: ", $e->getMessage(), "\n";
}

try{
	new Pool(1, \stdClass::class);
	echo "UNEXPECTED bad class\n";
}catch(\Exception $e){
	echo "BADCLASS: ", $e->getMessage(), "\n";
}

$p0 = new Pool(0);
try{
	$p0->submit(new NoopTask());
	echo "UNEXPECTED zero submit\n";
}catch(\RuntimeException $e){
	echo "ZERO: ", $e->getMessage(), "\n";
}

$p1 = new Pool(1, ThrowingCtorWorker::class);
try{
	$p1->submit(new NoopTask());
	echo "UNEXPECTED ctor throw\n";
}catch(\RuntimeException $e){
	echo "CTOR: ", $e->getMessage(), "\n";
}
$p1->shutdown();
echo "OK\n";
?>
--EXPECT--
NEG: pmmp\thread\Pool::__construct(): Argument #1 ($size) must be greater than or equal to 0
BADCLASS: The class provided (stdClass) does not extend Worker
ZERO: Cannot submit tasks to a Pool with size 0
CTOR: ctor failed
OK
